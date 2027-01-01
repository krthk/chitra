"""CloudKit writes. Never force-update a record or retry transport errors; only a
write CloudKit turned down as busy is sent again.

One delete is forced, without a change tag: that of a photo's relation to an album. The record holds
only the photo's place in the album, so there is no change of another device to lose, it is what
icloud.com sends, and deleting it twice does nothing more."""

import base64
import os
import time
from typing import Any, Callable, TypeVar

from pyicloud.common.cloudkit.models import CKModifyOperation, CKWriteRecord, CKZoneID, CKZoneIDReq
from pyicloud.services.photos.constants import AlbumTypeEnum
from pyicloud.services.photos.exceptions import PhotosApiError, PhotosAuthError, PhotosRateLimited
from pyicloud.services.photos.mappers import decode_encrypted_text, record_field_value
from pyicloud.services.photos.service import _new_album_position

from . import recording


def _new_album_id() -> str:
    """A new album's record name, chosen as pyicloud chooses it."""
    return os.urandom(16).hex().upper()

# CloudKit turned the request down, writing nothing, because the zone or service was busy, and
# asks for a retry. Right after an upload a relation write can meet "Sync zone CAS Op-Lock
# failed" (409 TRY_AGAIN_LATER, #267).
RETRYABLE_RECORD_ERRORS = frozenset({"THROTTLED", "TRY_AGAIN_LATER", "ZONE_BUSY"})
# An atomic batch turned down with no record at fault: every record says only ATOMIC_ERROR, so
# nothing was written and nothing names a cause. Straight after an upload, a lone relation got
# this where an earlier run got the busy 409 above (#274), so it is sent again the same way.
ATOMIC_ERROR = "ATOMIC_ERROR"
CONFLICTS = frozenset({"CONFLICT", "SERVER_RECORD_CHANGED"})
NOT_ACKNOWLEDGED = "NOT_ACKNOWLEDGED"  # ours: the answer has no record for this write
UNAVAILABLE = "UNAVAILABLE"  # ours: iCloud has no live photo by that name, so nothing was sent for it
ALBUM_ADD_BATCH = 100  # photos per add_batch_to_album request; CloudKit takes at most 200 records
ALBUM_REMOVE_BATCH = 100  # the same for remove_batch_from_album
ASSET_WRITE_BATCH = 100  # the same for update_assets
BUSY_BACKOFF_S = (0.5, 1.0, 2.0)  # the waits between tries; the last try's failure stands

_T = TypeVar("_T")


class NotConfirmed(Exception):
    """A write went out, and iCloud may or may not have taken it. Never send it again."""


class WritesUnavailable(ValueError):
    """``authorize()`` turned the next request down: the photos in ``unsent`` never went out, or
    iCloud turned them down as busy, so iCloud has none of them."""

    def __init__(self, unsent: list[str]) -> None:
        super().__init__("iCloud writes unavailable")
        self.unsent = unsent


def busy_code(exc: BaseException) -> str | None:
    """The code CloudKit gave for turning a request, or a record in it, down as busy, or
    ATOMIC_ERROR for an atomic batch it turned down with no record at fault."""
    payload = getattr(exc, "payload", None)
    if not isinstance(payload, dict):
        return None
    records = [r for r in payload.get("records") or [] if isinstance(r, dict)]
    code = next((e["serverErrorCode"] for e in (payload, *records)
                 if e.get("serverErrorCode") in RETRYABLE_RECORD_ERRORS), None)
    failed = {r["serverErrorCode"] for r in records if r.get("serverErrorCode")}
    return code or (ATOMIC_ERROR if failed == {ATOMIC_ERROR} else None)


def _ignore(code: str) -> None:
    del code


def _while_busy(write: Callable[[], _T], on_busy: Callable[[str], None]) -> _T:
    """Run a write, and again after a short wait each time CloudKit was too busy to take it."""
    waited = 0.0
    for tries, delay in enumerate(BUSY_BACKOFF_S, 1):
        try:
            with recording.attempt(tries, waited * 1000):
                return write()
        except PhotosApiError as exc:
            code = busy_code(exc)
            if code is None:
                raise
            on_busy(code)
        time.sleep(delay)
        waited = delay
    with recording.attempt(len(BUSY_BACKOFF_S) + 1, waited * 1000):
        return write()


def _lookup(client: Any, names: list[str], zone: CKZoneIDReq, authorize: Callable[[], bool]) -> Any:
    """Look records up, once ``authorize`` allows it. iCloud can answer 200 and mark a record itself
    busy: that raises as busy, to be sent again like a busy 409."""
    if not authorize():
        raise ValueError("iCloud writes unavailable")
    response = client.lookup(record_names=names, zone_id=zone)
    for record in response.records:
        code = getattr(record, "serverErrorCode", None)
        if code in RETRYABLE_RECORD_ERRORS:
            raise PhotosApiError(f"records/lookup: {code}",
                                 payload={"records": [{"recordName": getattr(record, "recordName", None),
                                                       "serverErrorCode": code}]})
    return response


def _photos(client: Any, asset_ids: list[str], zone: CKZoneIDReq, authorize: Callable[[], bool], *,
            allow_deleted: bool = False) -> dict[str, Any]:
    """The photos' records as iCloud has them now, by name; without those it can't change."""
    response = _while_busy(lambda: _lookup(client, asset_ids, zone, authorize), _ignore)
    return {record.recordName: record for record in response.records
            if getattr(record, "recordName", None) in asset_ids
            and getattr(record, "recordType", None) == "CPLAsset" and record.recordChangeTag
            and (allow_deleted or not (record_field_value(record, "isDeleted")
                                       or record_field_value(record, "isExpunged")))}


def _conflict(payload: Any) -> bool:
    if not isinstance(payload, dict):
        return False
    if payload.get("serverErrorCode") in CONFLICTS:
        return True
    return any(_conflict(record) for record in payload.get("records", []))


def _send_updates(library: Any, tags: dict[str, str], field_name: str, value: int) -> dict[str, tuple[str, Any]]:
    """One request setting one INT64 field of each photo in ``tags`` (record name -> change tag).

    Returns iCloud's answer per photo: its error code or "", and the field as stored if the
    answer says. Raises when iCloud gave no answer that settles anything.
    """
    operations = [CKModifyOperation(
        operationType="update",
        record=CKWriteRecord(
            recordName=asset_id,
            recordType="CPLAsset",
            recordChangeTag=tag,
            zoneID=CKZoneID(**library.zone_id),
            fields={field_name: {"type": "INT64", "value": value}},
        ),
    ) for asset_id, tag in tags.items()]
    whole = NOT_ACKNOWLEDGED  # what holds for a photo the answer leaves out
    try:
        # Several aren't atomic: one photo iCloud turns down doesn't stop the others.
        response = library._client.modify(operations=operations, zone_id=CKZoneIDReq(**library.zone_id),
                                          atomic=len(operations) == 1)
        answers = {str(getattr(r, "recordName", None)): ("", record_field_value(r, field_name))
                   for r in response.records if getattr(r, "recordType", None) == "CPLAsset"}
    except PhotosApiError as exc:
        # pyicloud raises if any record failed; the payload still has every record's answer.
        payload = exc.payload if isinstance(exc.payload, dict) else {}
        answers = {str(r.get("recordName")): (str(r.get("serverErrorCode") or ""),
                                              ((r.get("fields") or {}).get(field_name) or {}).get("value"))
                   for r in payload.get("records") or [] if isinstance(r, dict)}
        if not answers:  # turned down as one, before any record was looked at
            whole = busy_code(exc) or ("CONFLICT" if _conflict(payload) else "")
            if not whole:
                raise
    return {asset_id: answers.get(asset_id, (whole, None)) for asset_id in tags}


def update_assets(library: Any, asset_ids: list[str], field_name: str, value: int, *,
                  on_done: Callable[[list[str]], None], authorize: Callable[[], bool] = lambda: True) -> dict[str, str]:
    """Set one INT64 field, and nothing else, of up to ``ASSET_WRITE_BATCH`` photos of a library.

    Returns the code of each photo that isn't confirmed: ``UNAVAILABLE`` for one iCloud has no
    live record of, ``NOT_ACKNOWLEDGED`` for one an answer left out or didn't confirm, which
    iCloud may have taken, else iCloud's refusal. ``on_done`` hears the confirmed photos after
    every request: what is known survives a later one that raises.

    Each write carries the change tag of a lookup made just before. A photo that changed in
    between is looked up and sent once more; one turned down as busy is sent again. Neither is,
    once a photo is ``NOT_ACKNOWLEDGED``: they get that code too. Any other failure of a whole
    request raises and is never sent again: iCloud may have taken it. ``authorize`` is asked before
    every request, lookups included, and one it turns down raises.
    """
    client = library._client
    zone = CKZoneIDReq(**library.zone_id)
    failed: dict[str, str] = {}
    tags: dict[str, str] = {}  # the photos still to send
    look_up = list(asset_ids)
    conflicted: set[str] = set()
    delays = iter(BUSY_BACKOFF_S)
    tries, waited = 0, 0.0
    while True:
        if look_up:
            found = _photos(client, look_up, zone, authorize)
            for gone in [i for i in look_up if i not in found]:
                failed[gone] = UNAVAILABLE
                tags.pop(gone, None)  # looked up again after a conflict: not sent with its old tag
            tags.update({i: record.recordChangeTag for i, record in found.items()})
        if not tags:
            return failed
        if not authorize():
            raise ValueError("iCloud writes unavailable")
        tries += 1
        with recording.attempt(tries, waited * 1000):  # the modify sent again, not a lookup before it
            answers = _send_updates(library, tags, field_name, value)
        busy = [i for i, (code, _) in answers.items() if code in RETRYABLE_RECORD_ERRORS or code == ATOMIC_ERROR]
        delay = next(delays, None) if busy else None
        look_up = [i for i, (code, _) in answers.items() if code in CONFLICTS and i not in conflicted]
        conflicted.update(look_up)
        again = {i for i in busy if delay is not None} | set(look_up)
        tags = {i: tag for i, tag in tags.items() if i in again}
        failed.update({i: code for i, (code, _) in answers.items() if code and i not in again})
        stored = {i: saved for i, (code, saved) in answers.items() if not code}
        if confirmed := [i for i, saved in stored.items() if saved == value]:
            on_done(confirmed)
        if unsaid := [i for i, saved in stored.items() if saved is None]:
            # Accepted, but the answer leaves the field out. Only read again, never sent again.
            now = _photos(client, unsaid, zone, authorize, allow_deleted=field_name == "isDeleted")
            stored.update({i: record_field_value(record, field_name) for i, record in now.items()})
            if confirmed := [i for i in unsaid if stored[i] == value]:
                on_done(confirmed)
        failed.update({i: NOT_ACKNOWLEDGED for i, saved in stored.items() if saved != value})
        if tags and NOT_ACKNOWLEDGED in failed.values():
            # An answer that doesn't settle every photo ends the run: nothing more is sent, the
            # ones only turned down for now included.
            failed.update(dict.fromkeys(tags, NOT_ACKNOWLEDGED))
            return failed
        if delay is not None:
            time.sleep(delay)
        waited = delay or 0.0  # a conflict alone is sent again at once


def album_title_ok(title: Any) -> bool:
    """A title iCloud takes: not blank, no control characters, at most 4096 bytes."""
    return (isinstance(title, str) and bool(title.strip()) and len(title.encode("utf-8")) <= 4096
            and not any(ord(c) < 32 or c == "\x7f" for c in title))


def _album_ack_gaps(record: Any, title: str) -> list[str]:
    """The fields pyicloud checks in a new album's acknowledgement that this record lacks or
    has otherwise. Names only, never values."""
    gaps = [] if decode_encrypted_text(record, "albumNameEnc") == title else ["albumNameEnc"]
    gaps += [name for name, value in (("albumType", AlbumTypeEnum.ALBUM.value), ("isDeleted", 0))
             if record_field_value(record, name) != value]
    tag = getattr(record, "recordChangeTag", None)
    if not isinstance(tag, str) or not tag.strip():
        gaps.append("recordChangeTag")
    return gaps


def create_album(library: Any, title: str, *, authorize: Callable[[], bool] = lambda: True,
                 recovered: Callable[[list[str]], None] = lambda gaps: None) -> str:
    """Create a user album at the top level of the library; returns its id.

    The request pyicloud's correlated create sends, sent here so the album's record name is
    known whatever the reply says: pyicloud requires fields in the reply that iCloud leaves
    out (isDeleted, #263), and then can't say which album it made. A reply with everything
    pyicloud checks is the album. Otherwise the record is looked up by that name and must be
    a live album with this title (``recovered`` hears what the reply lacked, by field name);
    anything else fails. The create is never sent again, since the album may exist; the
    lookup is, while iCloud is too busy for it.
    """
    if not library.correlated_album_creation_available:
        raise ValueError("This library can't take a new album")
    album_id = _new_album_id()
    zone = CKZoneIDReq(**library.zone_id)
    operation = CKModifyOperation(
        operationType="create",
        record=CKWriteRecord(
            recordName=album_id,
            recordType="CPLAlbum",
            fields={"albumNameEnc": {"type": "ENCRYPTED_BYTES", "value": base64.b64encode(title.encode()).decode()},
                    "albumType": {"type": "INT64", "value": AlbumTypeEnum.ALBUM.value},
                    "isDeleted": {"type": "INT64", "value": 0},
                    "isExpunged": {"type": "INT64", "value": 0},
                    "position": {"type": "INT64", "value": _new_album_position()},
                    "sortType": {"type": "INT64", "value": 1},
                    "sortAscending": {"type": "INT64", "value": 1}},
        ),
    )
    if not authorize():
        raise ValueError("iCloud writes unavailable")
    response = library._client.modify(operations=[operation], zone_id=zone, atomic=True)
    reply = next((r for r in response.records if getattr(r, "recordName", None) == album_id
                  and getattr(r, "recordType", None) == "CPLAlbum"), None)
    gaps = _album_ack_gaps(reply, title) if reply is not None else ["recordName"]
    if gaps:
        found = _while_busy(lambda: _lookup(library._client, [album_id], zone, authorize), _ignore)
        stored = next((r for r in found.records if getattr(r, "recordName", None) == album_id
                       and getattr(r, "recordType", None) == "CPLAlbum"), None)
        if (stored is None or decode_encrypted_text(stored, "albumNameEnc") != title
                or record_field_value(stored, "albumType") not in (None, AlbumTypeEnum.ALBUM.value)
                or record_field_value(stored, "isDeleted") or record_field_value(stored, "isExpunged")):
            raise ValueError("iCloud's reply was unclear, and the album isn't stored as sent")
        recovered(gaps)
    return album_id


def _turned_down(exc: Exception) -> bool:
    """Whether iCloud said that it didn't take a write. A server error or no answer says nothing."""
    if isinstance(exc, (PhotosAuthError, PhotosRateLimited)):
        return True
    payload = getattr(exc, "payload", None)
    if not isinstance(payload, dict):
        return False
    if (getattr(exc, "status", None) or 0) >= 500 and busy_code(exc) is None:
        return False
    records = [r for r in payload.get("records") or [] if isinstance(r, dict)]
    codes = {str(entry["serverErrorCode"]) for entry in (payload, *records) if entry.get("serverErrorCode")}
    return bool(codes) and "INTERNAL_ERROR" not in codes


class RenamedElsewhere(ValueError):
    """The album no longer has the name the user saw: nothing was sent. ``title`` is the one it has."""

    def __init__(self, title: str) -> None:
        super().__init__("the album was renamed elsewhere")
        self.title = title


def _update_album(library: Any, album_id: str, field_name: str, value: dict[str, Any], *,
                  is_done: Callable[[Any | None], bool | None], authorize: Callable[[], bool]) -> str:
    """One update that sets only this field of a user album, as pyicloud's PhotoAlbum does. Returns the
    change tag the album had before it, or "" if nothing had to be sent.

    ``is_done`` says whether the album, None once it is gone, is as asked, or None if its record
    doesn't tell, and then nothing is sent. Asked before that, it may also raise to stop the update.
    The update carries the change tag of a lookup made just before. After a conflict the album is
    looked up and sent once more; while iCloud is too busy for it, it is sent again. An answer that
    doesn't confirm the update is settled by looking the album up. Raises ``NotConfirmed`` when iCloud
    may have taken it, anything else when it hasn't.
    """
    client = library._client
    zone = CKZoneIDReq(**library.zone_id)

    def current() -> Any | None:
        """The album as iCloud has it now, or None once it is gone."""
        response = _while_busy(lambda: _lookup(client, [album_id], zone, authorize), _ignore)
        record = next((r for r in response.records if getattr(r, "recordName", None) == album_id), None)
        error = getattr(record, "serverErrorCode", None)
        if record is None or (error and error != "NOT_FOUND"):
            raise ValueError(f"iCloud didn't say how the album is now: {error or 'no answer for it'}")
        return None if error else _unless_deleted(record)

    def send(tag: str) -> Any:
        if not authorize():
            raise ValueError("iCloud writes unavailable")
        operation = CKModifyOperation(
            operationType="update",
            record=CKWriteRecord(recordName=album_id, recordType="CPLAlbum", recordChangeTag=tag,
                                 fields={field_name: value}),
        )
        try:
            return client.modify(operations=[operation], zone_id=zone, atomic=True)
        except Exception as exc:
            if _turned_down(exc):
                raise
            raise NotConfirmed(str(exc)) from exc

    for last_try in (False, True):
        album = current()
        done = is_done(album)
        if done is None:
            raise ValueError("iCloud didn't say how the album is now")
        if done:
            return ""
        if (getattr(album, "recordType", None) != "CPLAlbum" or not album.recordChangeTag
                or record_field_value(album, "albumType") not in (None, AlbumTypeEnum.ALBUM.value)):
            raise ValueError("not a user album")
        tag = str(album.recordChangeTag)
        try:
            response = _while_busy(lambda: send(tag), _ignore)
            break
        except PhotosApiError as exc:
            if last_try or not _conflict(exc.payload):
                raise
    try:
        if (any(getattr(r, "recordName", None) == album_id and is_done(_unless_deleted(r)) for r in response.records)
                or is_done(current())):
            return tag
    except Exception as exc:
        raise NotConfirmed(str(exc)) from exc
    raise NotConfirmed("iCloud took the change, but doesn't have the album so")


def _unless_deleted(album: Any) -> Any | None:
    """This album's record, or None if it says that the album is gone."""
    gone = (getattr(album, "deleted", False) is True  # a tombstone
            or record_field_value(album, "isDeleted") or record_field_value(album, "isExpunged"))
    return None if gone else album


def delete_album(library: Any, album_id: str, *, authorize: Callable[[], bool] = lambda: True) -> None:
    """Delete a user album (``_update_album``). The photos in it are left alone. An album that is
    already gone counts as done."""
    _update_album(library, album_id, "isDeleted", {"type": "INT64", "value": 1},
                  is_done=lambda album: album is None, authorize=authorize)


def rename_album(library: Any, album_id: str, title: str, old_title: str, *,
                 authorize: Callable[[], bool] = lambda: True) -> str:
    """Give a user album another name (``_update_album``, whose tag this returns). One that has the
    name already counts as done. Raises ``RenamedElsewhere`` if its name is no longer ``old_title``,
    also when that shows only after a conflict."""
    def is_done(album: Any | None) -> bool | None:
        if album is None:
            raise ValueError("the album is gone")
        now = decode_encrypted_text(album, "albumNameEnc")
        if now is None and old_title:
            return None
        if now is not None and now not in (title, old_title):
            raise RenamedElsewhere(now)
        return now == title
    return _update_album(
        library, album_id, "albumNameEnc",
        {"type": "ENCRYPTED_BYTES", "value": base64.b64encode(title.encode()).decode()},
        is_done=is_done, authorize=authorize)


def album_relation(library: Any, asset_id: str, album_id: str) -> CKModifyOperation:
    """The create that makes an asset a member of a user album: one CPLContainerRelation, as
    Photos writes it."""
    return CKModifyOperation(
        operationType="create",
        record=CKWriteRecord(
            recordName=f"{asset_id}-IN-{album_id}",
            recordType="CPLContainerRelation",
            zoneID=CKZoneID(**library.zone_id),
            fields={"itemId": {"type": "STRING", "value": asset_id},
                    "containerId": {"type": "STRING", "value": album_id},
                    "position": {"type": "INT64", "value": 1024}},
        ),
    )


def add_to_album(library: Any, asset_id: str, album_id: str, *, authorize: Callable[[], bool] = lambda: True,
                 on_busy: Callable[[str], None] = lambda code: None) -> bool:
    """Make an asset a member of a user album (``album_relation``). For a photo just read back
    from the album's own zone: unlike ``add_batch_to_album``, this doesn't check that it is there.

    A relation that already exists (the photo was in the album) counts as done, and returns
    True. ``on_busy`` hears each time CloudKit was too busy to take it, before it is sent again.
    """
    zone = CKZoneIDReq(**library.zone_id)
    client = library._client
    operation = album_relation(library, asset_id, album_id)
    name = operation.record.recordName

    def write() -> bool:
        if not authorize():
            raise ValueError("iCloud writes unavailable")
        try:
            response = client.modify(operations=[operation], zone_id=zone, atomic=True)
        except PhotosApiError as exc:
            if _conflict(exc.payload):
                return True
            raise
        if not any(getattr(r, "recordName", None) == name for r in response.records):
            raise ValueError("iCloud did not acknowledge the album change")
        return False
    return _while_busy(write, on_busy)


def add_batch_to_album(library: Any, asset_ids: list[str], album_id: str, *, on_added: Callable[[list[str]], None],
                       on_unavailable: Callable[[list[str]], None],
                       authorize: Callable[[], bool] = lambda: True,
                       on_busy: Callable[[str], None] = lambda code: None) -> dict[str, str]:
    """``add_to_album`` for up to ``ALBUM_ADD_BATCH`` photos in one request; returns the error
    code of each photo sent that isn't confirmed: ``NOT_ACKNOWLEDGED`` for one an answer left out,
    which iCloud may have taken, else iCloud's refusal.

    The photos are looked up first: iCloud takes a relation to a photo that has no record in the
    zone, as many Shared Library photos don't, and Apple's devices then delete it (#684).
    ``on_unavailable`` hears those without a live record (maybe none) once the lookup has answered
    and before anything is sent, so that is known even if the write raises; nothing is sent for them.

    The same record per photo, in a batch that isn't atomic, so one refused photo doesn't
    keep the others out. ``on_added`` hears the photos iCloud confirmed after every request:
    what is known survives a later one that raises. Only photos turned down as busy are sent
    again. Any other failure of the whole request raises and is never sent again: iCloud may
    have taken it. ``WritesUnavailable`` says which photos were never taken when ``authorize``
    turns a request down; those may be sent again.
    """
    zone = CKZoneIDReq(**library.zone_id)
    if not authorize():
        raise WritesUnavailable(list(asset_ids))
    found = _photos(library._client, asset_ids, zone, authorize)
    on_unavailable([asset_id for asset_id in asset_ids if asset_id not in found])
    return _send_relations(
        library, {asset_id: album_relation(library, asset_id, album_id) for asset_id in asset_ids if asset_id in found},
        so_already=CONFLICTS, on_done=on_added, authorize=authorize, on_busy=on_busy)


def remove_batch_from_album(library: Any, asset_ids: list[str], album_id: str, *,
                            on_removed: Callable[[list[str]], None], authorize: Callable[[], bool] = lambda: True,
                            on_busy: Callable[[str], None] = lambda code: None) -> dict[str, str]:
    """Take up to ``ALBUM_REMOVE_BATCH`` photos out of a user album in one request, by deleting their
    relations. The photos stay, as does their place in other albums.

    Returns the code of each photo that isn't confirmed, hears of the others through ``on_removed``,
    and sends again or raises, all as ``add_batch_to_album`` does. Nothing is looked up first: a photo
    that is no longer in the album counts as removed.
    """
    return _send_relations(
        library, {asset_id: CKModifyOperation(operationType="forceDelete", record=CKWriteRecord(
            recordName=f"{asset_id}-IN-{album_id}", recordType="CPLContainerRelation",
            zoneID=CKZoneID(**library.zone_id))) for asset_id in asset_ids},
        so_already=frozenset({"NOT_FOUND"}), on_done=on_removed, authorize=authorize, on_busy=on_busy)


def _send_relations(library: Any, pending: dict[str, CKModifyOperation], *, so_already: frozenset[str],
                    on_done: Callable[[list[str]], None], authorize: Callable[[], bool],
                    on_busy: Callable[[str], None]) -> dict[str, str]:
    """Send one relation write per photo in a request that isn't atomic, and those turned down as busy
    again; returns the code of each photo that isn't confirmed. ``so_already`` are the refusals which
    say that the relation is as asked. A delete is confirmed only by an answer that says deleted."""
    refused: dict[str, str] = {}
    if not pending:
        return refused
    waited = 0.0
    for tries, delay in enumerate((*BUSY_BACKOFF_S, None), 1):
        if not authorize():
            raise WritesUnavailable(list(pending))
        busy = whole = ""  # whole: every photo's, when the request was turned down as one
        try:
            with recording.attempt(tries, waited * 1000):
                response = library._client.modify(operations=list(pending.values()),
                                                  zone_id=CKZoneIDReq(**library.zone_id), atomic=False)
            answers = {str(getattr(r, "recordName", None)): ("", getattr(r, "deleted", False) is True)
                       for r in response.records}
        except PhotosApiError as exc:
            # pyicloud raises if any record failed; the payload still has every record's answer.
            payload = exc.payload if isinstance(exc.payload, dict) else {}
            answers = {str(r.get("recordName")): (str(r.get("serverErrorCode") or ""), r.get("deleted") is True)
                       for r in payload.get("records") or [] if isinstance(r, dict)}
            if not answers:
                code = busy_code(exc)
                if code is None or delay is None:
                    raise
                busy = whole = code
        done, again = [], {}
        for asset_id, operation in pending.items():
            code, deleted = answers.get(operation.record.recordName, (whole or NOT_ACKNOWLEDGED, False))
            if not code and operation.operationType == "forceDelete" and not deleted:
                code = NOT_ACKNOWLEDGED
            if not code or code in so_already:
                done.append(asset_id)
            elif delay is not None and (code in RETRYABLE_RECORD_ERRORS or code == ATOMIC_ERROR):
                again[asset_id] = operation
                busy = code
            else:
                refused[asset_id] = code
        if done:
            on_done(done)
        pending = again
        if not pending or delay is None:
            break
        on_busy(busy)
        time.sleep(delay)
        waited = delay
    return refused
