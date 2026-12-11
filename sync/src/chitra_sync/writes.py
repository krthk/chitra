"""Single-asset CloudKit writes. Never force-update a record or retry transport errors."""

from typing import Any, Callable

from pyicloud.common.cloudkit.models import CKModifyOperation, CKWriteRecord, CKZoneID, CKZoneIDReq
from pyicloud.services.photos.exceptions import PhotosApiError
from pyicloud.services.photos.mappers import record_field_value


def _record(client: Any, asset_id: str, zone: CKZoneIDReq) -> Any:
    response = client.lookup(record_names=[asset_id], zone_id=zone)
    for record in response.records:
        if (getattr(record, "recordName", None) == asset_id
                and getattr(record, "recordType", None) == "CPLAsset"):
            if record_field_value(record, "isDeleted") or record_field_value(record, "isExpunged"):
                raise ValueError("Cannot favorite a deleted asset")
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


def set_favorite(library: Any, asset_id: str, favorite: bool,
                 *, authorize: Callable[[], bool] = lambda: True) -> None:
    """Look up a fresh CPLAsset and change only isFavorite in its actual library zone."""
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
                fields={"isFavorite": {"type": "INT64", "value": int(favorite)}},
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
                raise ValueError("iCloud did not acknowledge the favorite change")
            confirmed = record_field_value(records[0], "isFavorite")
            if confirmed is None:
                confirmed = record_field_value(_record(client, asset_id, zone), "isFavorite")
            if confirmed != int(favorite):
                raise ValueError("iCloud did not confirm the favorite state")
            return
        except PhotosApiError as exc:
            if attempt or not _conflict(exc.payload):
                raise
