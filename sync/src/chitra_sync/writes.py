"""Single-asset CloudKit writes. Never force-update a record or retry transport errors; only a
write CloudKit turned down as busy is sent again."""

import time
from typing import Any, Callable, TypeVar

from pyicloud.common.cloudkit.models import CKModifyOperation, CKWriteRecord, CKZoneID, CKZoneIDReq
from pyicloud.services.photos.constants import AlbumTypeEnum
from pyicloud.services.photos.exceptions import PhotosApiError, PhotosServiceException
from pyicloud.services.photos.mappers import decode_encrypted_text, record_field_value

# What pyicloud says when it can't match iCloud's reply to the album it asked for. The album
# may well exist: iCloud leaves isDeleted out of album records, which pyicloud requires (#263).
UNCERTAIN_ALBUM_CREATE = "Album creation outcome is uncertain"

# CloudKit turned the request down, writing nothing, because the zone or service was busy, and
# asks for a retry. Right after an upload a relation write can meet "Sync zone CAS Op-Lock
# failed" (409 TRY_AGAIN_LATER, #267).
RETRYABLE_RECORD_ERRORS = frozenset({"THROTTLED", "TRY_AGAIN_LATER", "ZONE_BUSY"})
BUSY_BACKOFF_S = (0.5, 1.0, 2.0)  # the waits between tries; the last try's failure stands

_T = TypeVar("_T")


def busy_code(exc: BaseException) -> str | None:
    """The code CloudKit gave for turning a request, or a record in it, down as busy."""
    payload = getattr(exc, "payload", None)
    if not isinstance(payload, dict):
        return None
    entries = [payload, *(r for r in payload.get("records") or [] if isinstance(r, dict))]
    return next((e["serverErrorCode"] for e in entries if e.get("serverErrorCode") in RETRYABLE_RECORD_ERRORS), None)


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


def _record(client: Any, asset_id: str, zone: CKZoneIDReq, *, allow_deleted: bool = False) -> Any:
    response = client.lookup(record_names=[asset_id], zone_id=zone)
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
    """Look up a fresh CPLAsset and update a single INT64 field in its actual library zone."""
    _while_busy(lambda: _update_int_field_once(library, asset_id, field_name, expected_value, authorize=authorize),
                lambda code: None)


def _update_int_field_once(library: Any, asset_id: str, field_name: str, expected_value: int,
                           *, authorize: Callable[[], bool]) -> None:
    zone = CKZoneIDReq(**library.zone_id)
    client = library.all._client
    for attempt in range(2):
        record = _record(client, asset_id, zone)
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
        try:
            if not authorize():
                raise ValueError("iCloud writes unavailable")
            response = client.modify(operations=[operation], zone_id=zone, atomic=True)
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
                    _record(client, asset_id, zone, allow_deleted=(field_name == "isDeleted")),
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


def _listed_albums(library: Any) -> dict[str, Any]:
    """The live user albums in the listing album sync reads, by id."""
    return {str(record.recordName): record for record in library._fetch_album_records()
            if not record_field_value(record, "isDeleted")
            and record_field_value(record, "albumType") in (None, AlbumTypeEnum.ALBUM.value)}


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

    Through pyicloud's correlated create, which checks iCloud's acknowledgement. When pyicloud
    calls the outcome uncertain, the album listing decides: exactly one new album with this
    exact title is the one just made (``recovered`` hears what the listed record lacks, by
    field name). Anything else fails. Never retried, since the album may exist.
    """
    before = set(_listed_albums(library))
    if not authorize():  # right before the write: the listing took a request
        raise ValueError("iCloud writes unavailable")
    try:
        album = library.create_album_correlated(title)
    except PhotosServiceException as exc:
        if UNCERTAIN_ALBUM_CREATE not in str(exc):
            raise
        new = [(album_id, record) for album_id, record in _listed_albums(library).items()
               if album_id not in before and decode_encrypted_text(record, "albumNameEnc") == title]
        if len(new) != 1:
            raise ValueError(f"iCloud's reply was unclear and the album listing shows {len(new)} new "
                             "album(s) with this title") from exc
        album_id, record = new[0]
        recovered(_album_ack_gaps(record, title))
        return album_id
    album_id = getattr(album, "id", None)
    if not album_id:
        raise ValueError("iCloud did not acknowledge the new album")
    return str(album_id)


def add_to_album(library: Any, asset_id: str, album_id: str, *, authorize: Callable[[], bool] = lambda: True,
                 on_busy: Callable[[str], None] = lambda code: None) -> None:
    """Make an asset a member of a user album: one CPLContainerRelation, as Photos writes it.

    A relation that already exists (the photo was in the album) counts as done. ``on_busy``
    hears each time CloudKit was too busy to take it, before it is sent again.
    """
    zone = CKZoneIDReq(**library.zone_id)
    client = library.all._client
    name = f"{asset_id}-IN-{album_id}"
    operation = CKModifyOperation(
        operationType="create",
        record=CKWriteRecord(
            recordName=name,
            recordType="CPLContainerRelation",
            zoneID=CKZoneID(**library.zone_id),
            fields={"itemId": {"type": "STRING", "value": asset_id},
                    "containerId": {"type": "STRING", "value": album_id},
                    "position": {"type": "INT64", "value": 1024}},
        ),
    )

    def write() -> None:
        if not authorize():
            raise ValueError("iCloud writes unavailable")
        try:
            response = client.modify(operations=[operation], zone_id=zone, atomic=True)
        except PhotosApiError as exc:
            if _conflict(exc.payload):
                return
            raise
        if not any(getattr(r, "recordName", None) == name for r in response.records):
            raise ValueError("iCloud did not acknowledge the album change")
    _while_busy(write, on_busy)


def set_favorite(library: Any, asset_id: str, favorite: bool,
                 *, authorize: Callable[[], bool] = lambda: True) -> None:
    """Look up a fresh CPLAsset and change only isFavorite in its actual library zone."""
    _update_int_field(library, asset_id, "isFavorite", int(favorite), authorize=authorize)


def delete_asset(library: Any, asset_id: str,
                 *, authorize: Callable[[], bool] = lambda: True) -> None:
    """Look up a fresh CPLAsset and set only isDeleted=1 (Recently Deleted, never expunged)."""
    _update_int_field(library, asset_id, "isDeleted", 1, authorize=authorize)
