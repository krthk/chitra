"""Single-asset CloudKit writes. Never force-update a record or retry transport errors; only a
write CloudKit turned down as busy is sent again."""

import base64
import os
import time
from typing import Any, Callable, TypeVar

from pyicloud.common.cloudkit.models import CKModifyOperation, CKWriteRecord, CKZoneID, CKZoneIDReq
from pyicloud.services.photos.constants import AlbumTypeEnum
from pyicloud.services.photos.exceptions import PhotosApiError
from pyicloud.services.photos.mappers import decode_encrypted_text, record_field_value
from pyicloud.services.photos.service import _new_album_position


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
NOT_ACKNOWLEDGED = "NOT_ACKNOWLEDGED"  # ours: the answer has no record for this write
ALBUM_ADD_BATCH = 100  # photos per add_batch_to_album request; CloudKit takes at most 200 records
BUSY_BACKOFF_S = (0.5, 1.0, 2.0)  # the waits between tries; the last try's failure stands

_T = TypeVar("_T")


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
    for delay in BUSY_BACKOFF_S:
        try:
            return write()
        except PhotosApiError as exc:
            code = busy_code(exc)
            if code is None:
                raise
            on_busy(code)
        time.sleep(delay)
    return write()


def _lookup(client: Any, name: str, zone: CKZoneIDReq) -> Any:
    """Look one record up. iCloud can answer 200 and mark the record itself busy: that raises
    as busy, to be sent again like a busy 409."""
    response = client.lookup(record_names=[name], zone_id=zone)
    for record in response.records:
        code = getattr(record, "serverErrorCode", None)
        if code in RETRYABLE_RECORD_ERRORS:
            raise PhotosApiError(f"records/lookup: {code}",
                                 payload={"records": [{"recordName": name, "serverErrorCode": code}]})
    return response


def _record(client: Any, asset_id: str, zone: CKZoneIDReq, *, allow_deleted: bool = False) -> Any:
    response = _lookup(client, asset_id, zone)
    for record in response.records:
        if (getattr(record, "recordName", None) == asset_id
                and getattr(record, "recordType", None) == "CPLAsset"):
            if not allow_deleted and (record_field_value(record, "isDeleted") or record_field_value(record, "isExpunged")):
                raise ValueError("Cannot modify a deleted asset")
            if not record.recordChangeTag:
                raise ValueError("Asset has no CloudKit change tag")
            return record
    raise ValueError("Asset is unavailable in its iCloud library")


def _conflict(payload: Any) -> bool:
    if not isinstance(payload, dict):
        return False
    if payload.get("serverErrorCode") in ("CONFLICT", "SERVER_RECORD_CHANGED"):
        return True
    return any(_conflict(record) for record in payload.get("records", []))


def _update_int_field(library: Any, asset_id: str, field_name: str, expected_value: int,
                      *, authorize: Callable[[], bool] = lambda: True) -> None:
    """Look up a fresh CPLAsset and update a single INT64 field in its actual library zone.

    Each request CloudKit turns down as busy is sent again on its own: a read after an
    accepted write must not start the write over (it may have deleted the record)."""
    zone = CKZoneIDReq(**library.zone_id)
    client = library._client
    for attempt in range(2):
        record = _while_busy(lambda: _record(client, asset_id, zone), _ignore)
        operation = CKModifyOperation(
            operationType="update",
            record=CKWriteRecord(
                recordName=asset_id,
                recordType="CPLAsset",
                recordChangeTag=record.recordChangeTag,
                zoneID=CKZoneID(**library.zone_id),
                fields={field_name: {"type": "INT64", "value": expected_value}},
            ),
        )

        def write(operation: CKModifyOperation = operation) -> Any:
            if not authorize():
                raise ValueError("iCloud writes unavailable")
            return client.modify(operations=[operation], zone_id=zone, atomic=True)
        try:
            response = _while_busy(write, _ignore)
            # Typed clients raise PhotosApiError for per-record errors. Also reject a
            # malformed/empty response rather than assuming the write reached iCloud.
            records = [r for r in response.records
                       if getattr(r, "recordName", None) == asset_id
                       and getattr(r, "recordType", None) == "CPLAsset"]
            if not records:
                raise ValueError(f"iCloud did not acknowledge the {field_name} change")
            confirmed = record_field_value(records[0], field_name)
            if confirmed is None:
                confirmed = record_field_value(
                    _while_busy(lambda: _record(client, asset_id, zone, allow_deleted=(field_name == "isDeleted")),
                                _ignore),
                    field_name,
                )
            if confirmed != expected_value:
                raise ValueError(f"iCloud did not confirm the {field_name} state")
            return
        except PhotosApiError as exc:
            if attempt or not _conflict(exc.payload):
                raise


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
        found = _while_busy(lambda: _lookup(library._client, album_id, zone), _ignore)
        stored = next((r for r in found.records if getattr(r, "recordName", None) == album_id
                       and getattr(r, "recordType", None) == "CPLAlbum"), None)
        if (stored is None or decode_encrypted_text(stored, "albumNameEnc") != title
                or record_field_value(stored, "albumType") not in (None, AlbumTypeEnum.ALBUM.value)
                or record_field_value(stored, "isDeleted") or record_field_value(stored, "isExpunged")):
            raise ValueError("iCloud's reply was unclear, and the album isn't stored as sent")
        recovered(gaps)
    return album_id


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
    """Make an asset a member of a user album (``album_relation``).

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
                       authorize: Callable[[], bool] = lambda: True,
                       on_busy: Callable[[str], None] = lambda code: None) -> dict[str, str]:
    """``add_to_album`` for up to ``ALBUM_ADD_BATCH`` photos in one request; returns the error
    code of each photo that isn't confirmed: ``NOT_ACKNOWLEDGED`` for one an answer left out,
    which iCloud may have taken, else iCloud's refusal.

    The same record per photo, in a batch that isn't atomic, so one refused photo doesn't
    keep the others out. ``on_added`` hears the photos iCloud confirmed after every request:
    what is known survives a later one that raises. Only photos turned down as busy are sent
    again. Any other failure of the whole request raises and is never sent again: iCloud may
    have taken it.
    """
    zone = CKZoneIDReq(**library.zone_id)
    pending = {f"{asset_id}-IN-{album_id}": asset_id for asset_id in asset_ids}
    refused: dict[str, str] = {}
    for delay in (*BUSY_BACKOFF_S, None):
        if not authorize():
            raise ValueError("iCloud writes unavailable")
        operations = [album_relation(library, asset_id, album_id) for asset_id in pending.values()]
        busy = whole = ""  # whole: every photo's, when the request was turned down as one
        try:
            response = library._client.modify(operations=operations, zone_id=zone, atomic=False)
            answers = {str(getattr(r, "recordName", None)): "" for r in response.records}
        except PhotosApiError as exc:
            # pyicloud raises if any record failed; the payload still has every record's answer.
            payload = exc.payload if isinstance(exc.payload, dict) else {}
            answers = {str(r.get("recordName")): str(r.get("serverErrorCode") or "")
                       for r in payload.get("records") or [] if isinstance(r, dict)}
            if not answers:
                code = busy_code(exc)
                if code is None or delay is None:
                    raise
                busy = whole = code
        added, again = [], {}
        for name, asset_id in pending.items():
            code = answers.get(name, whole or NOT_ACKNOWLEDGED)
            if code in ("", "CONFLICT", "SERVER_RECORD_CHANGED"):  # a conflict: it was in the album
                added.append(asset_id)
            elif delay is not None and (code in RETRYABLE_RECORD_ERRORS or code == ATOMIC_ERROR):
                again[name] = asset_id
                busy = code
            else:
                refused[asset_id] = code
        if added:
            on_added(added)
        pending = again
        if not pending or delay is None:
            break
        on_busy(busy)
        time.sleep(delay)
    return refused


def set_favorite(library: Any, asset_id: str, favorite: bool,
                 *, authorize: Callable[[], bool] = lambda: True) -> None:
    """Look up a fresh CPLAsset and change only isFavorite in its actual library zone."""
    _update_int_field(library, asset_id, "isFavorite", int(favorite), authorize=authorize)


def delete_asset(library: Any, asset_id: str,
                 *, authorize: Callable[[], bool] = lambda: True) -> None:
    """Look up a fresh CPLAsset and set only isDeleted=1 (Recently Deleted, never expunged)."""
    _update_int_field(library, asset_id, "isDeleted", 1, authorize=authorize)
