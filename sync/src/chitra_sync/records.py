"""Stateless parsing of CloudKit asset, master, album and face records.

Everything here takes records (or values from them) and returns values: no requests, no
session, no catalog writes. ``server.py`` and the upload code turn the results into work.
"""

from __future__ import annotations

import base64
import datetime as dt
import json
import math
import plistlib
import struct
import time
from pathlib import Path
from typing import Any, Iterable, Iterator
from urllib.parse import parse_qs, urlparse

from pydantic import ValidationError
from pyicloud.common.cloudkit.models import CKErrorItem, CKLookupResponse, CKRecord
from pyicloud.services.photos.service import PhotoAsset

from .db import AssetDetails, AssetFace, AssetRow, FaceCropRow, LibraryMember, PersonRow, compute_local_day


_ALLOWED_ASSET_HOST_SUFFIXES = (
    "icloud-content.com",
    "icloud-content.com.cn",
    "icloud.com",
    "icloud.com.cn",
    "apple-cloudkit.com",
    "apple.com",
    "cdn-apple.com",
    "mzstatic.com",
)


def _is_safe_asset_url(url: Any) -> bool:
    """Allow only HTTPS URLs pointing at Apple/iCloud CDN hosts with no embedded credentials."""
    if not isinstance(url, str) or not url:
        return False
    parsed = urlparse(url)
    if parsed.scheme.lower() != "https":
        return False
    if parsed.username is not None or parsed.password is not None:
        return False
    host = (parsed.hostname or "").lower().rstrip(".")
    if not host:
        return False
    return any(host == suffix or host.endswith("." + suffix) for suffix in _ALLOWED_ASSET_HOST_SUFFIXES)


def _field_val(record: Any, field_name: str, default: Any = None) -> Any:
    if isinstance(record, dict):
        fields = record.get("fields", record)
    else:
        fields = getattr(record, "fields", None)
    if fields is None:
        return default
    if hasattr(fields, "get_value"):
        val = fields.get_value(field_name)
        return default if val is None else val
    if isinstance(fields, dict):
        raw = fields.get(field_name)
        if isinstance(raw, dict) and "value" in raw:
            return raw["value"]
        return default if raw is None else raw
    return default


def _extract_master_ref_name(record: Any) -> str | None:
    ref = _field_val(record, "masterRef", None)
    if ref is None:
        return None
    name = getattr(ref, "recordName", None)
    if name:
        return str(name)
    if isinstance(ref, dict) and ref.get("recordName"):
        return str(ref["recordName"])
    return None


def _normalize_item_type(raw_type: Any) -> str:
    s = str(raw_type or "image").strip().lower()
    if s in ("movie", "video"):
        return "video"
    return "image"


# pyicloud calls every asset it cannot place a "movie", and then offers its video resources
# (no "thumb"/"medium" JPEGs), so photo formats missing from its UTI table synced and
# downloaded as videos (#275). Teach it these photo UTIs once, on the class that every
# library, album and Shared Stream asset (a PhotoAsset subclass) reads them from.
_PHOTO_UTI_EXTENSIONS = {
    "org.webmproject.webp": ".WEBP",
    "public.avif": ".AVIF",
    "public.jpeg-xl": ".JXL",
    "com.compuserve.gif": ".GIF",
    "public.tiff": ".TIFF",
    "com.microsoft.bmp": ".BMP",
    "public.jpeg-2000": ".JP2",
    "com.adobe.photoshop-image": ".PSD",
}
PhotoAsset.ITEM_TYPES.update(dict.fromkeys(_PHOTO_UTI_EXTENSIONS, "image"))
PhotoAsset.FILE_TYPE_EXTENSIONS.update(_PHOTO_UTI_EXTENSIONS)


def _extract_record_download_url(record: Any, field_name: str) -> str | None:
    token = _field_val(record, field_name, None)
    if token is None:
        return None
    if isinstance(token, dict):
        url = token.get("downloadURL")
    else:
        url = getattr(token, "downloadURL", None)
    if not url:
        return None
    url_str = str(url)
    return url_str if _is_safe_asset_url(url_str) else None


def _link_expiry(url: str) -> int | None:
    """When a signed link ends (Unix seconds), from its `e` parameter; None if it doesn't say.

    The parameter is Apple's and undocumented, so anything but a time within a day is ignored.
    """
    value = parse_qs(urlparse(url).query).get("e", [""])[0]
    if not (value.isascii() and value.isdigit() and len(value) <= 12):
        return None
    now = time.time()
    return int(value) if now <= int(value) <= now + 86400 else None


# The JPEGs of a photo as edited, and the poster of an edited video, best first for each tier. iCloud keeps
# them on the CPLAsset, which has none of a photo without edits; pyicloud's ``versions`` are the CPLMaster's,
# the files as taken (#678).
_RENDERED_FILES = {
    "thumb": ("resJPEGThumb", "resJPEGMed"),
    "preview_source": ("resJPEGThumb", "resJPEGMed"),
    "display": ("resJPEGMed", "resJPEGLarge", "resJPEGFull"),
    "edited": ("resJPEGFull", "resJPEGLarge", "resJPEGMed"),
}
# The record fields _rendered_key() reads: all that the backfill (027) asks for.
EDIT_KEYS = [f"{name}Fingerprint" for name in ("resJPEGThumb", *_RENDERED_FILES["edited"])]


def _rendered_files(asset_rec: Any, tier: str) -> list[tuple[str, str, str | None]]:
    """The (name, fingerprint, url) of each file as edited that serves ``tier``, best first."""
    return [(name, str(fingerprint), _extract_record_download_url(asset_rec, f"{name}Res"))
            for name in _RENDERED_FILES.get(tier, ())
            if (fingerprint := _field_val(asset_rec, f"{name}Fingerprint"))]


def _rendered_key(asset_rec: Any, tier: str) -> str:
    """The cache key of the photo as edited in ``tier``; "" if iCloud has no such file."""
    return next((fingerprint for _, fingerprint, _ in _rendered_files(asset_rec, tier)), "")


def _version_checksum(version: Any) -> str:
    """The checksum of one of pyicloud's ``versions``."""
    return str(version.get("checksum") or version.get("fileChecksum") or "") if isinstance(version, dict) else ""


def _files_to_fetch(asset: Any, tier: str, candidate_versions: tuple[str, ...]) -> list[tuple[str, str | None]]:
    """The files of the photo as it is now, best first: the name and url of one as edited, or the name alone
    of one of pyicloud's versions, as taken. With edits never those as taken, should the others fail: they
    would stay under the key of the edited one."""
    versions = getattr(asset, "versions", {}) or {}
    if rendered := _rendered_files(getattr(asset, "asset_record", None), tier):
        return [(name, url) for name, _, url in rendered if url]
    return [(v, None) for v in candidate_versions if v in versions]


def _edits(asset: Any) -> tuple[str, str, bool]:
    """What the catalog should have for the photo as it is now: ``edited_checksum``, ``edited_thumb_checksum``
    and ``has_adjustments``."""
    row = _asset_to_row(asset, "")
    return row.edited_checksum, row.edited_thumb_checksum, bool(row.has_adjustments)


def _files_to_post(asset: Any, video: bool) -> list[tuple[str, str]]:
    """The url and the extension of each file of a photo or video that others may see, the best
    first: about screen size, or else full size. Never iCloud's thumbnail or its smallest video.

    The CPLMaster has the files as taken, and the CPLAsset those with the user's edits. So with
    edits only the latter's count, or a post could show what the user cut away. (pyicloud's
    ``versions`` are the CPLMaster's, edited or not.)
    """
    record, master = asset.asset_record, asset.master_record
    rendered = ("resVidMed", "resVidFull") if video else ("resJPEGMed", "resJPEGLarge", "resJPEGFull")
    edited = _field_val(record, "adjustmentType") or any(
        _field_val(record, f"{name}Res") is not None
        for name in ("resJPEGThumb", "resJPEGMed", "resJPEGLarge", "resJPEGFull",
                     "resVidSmall", "resVidMed", "resVidFull", "resVidCompl"))
    if edited:
        source, names = record, rendered
    else:
        source, names = master, (rendered[0], "resOriginal")
    files = []
    for name in names:
        if url := _extract_record_download_url(source, f"{name}Res"):
            as_taken = Path(str(getattr(asset, "filename", "") or "")).suffix if video or name == "resOriginal" else ""
            ext = PhotoAsset.FILE_TYPE_EXTENSIONS.get(_field_val(source, f"{name}FileType")) or as_taken
            files.append((url, ext.lower() or (".mp4" if video else ".jpg")))
    return files


def _original_link(asset: Any) -> dict[str, Any] | None:
    """The url, size and (if known) expires of the asset's original; None when iCloud lists none."""
    record = getattr(asset, "master_record", None)
    url = _extract_record_download_url(record, "resOriginalRes")
    file = _field_val(record, "resOriginalRes", None)
    size = file.get("size") if isinstance(file, dict) else getattr(file, "size", None)
    if url is None or not isinstance(size, int):
        return None
    expires = _link_expiry(url)
    return {"url": url, "size": size, **({} if expires is None else {"expires": expires})}


def _valid_lat_lon(lat: Any, lon: Any) -> tuple[float, float] | None:
    try:
        flat = float(lat)
        flon = float(lon)
    except (TypeError, ValueError):
        return None
    if not (math.isfinite(flat) and math.isfinite(flon)):
        return None
    if not (-90.0 <= flat <= 90.0 and -180.0 <= flon <= 180.0):
        return None
    # Apple uses (0, 0) / (-180, -180) as uninitialized location sentinels.
    if flat == 0.0 and flon == 0.0:
        return None
    return (flat, flon)


def _find_coords_in_obj(obj: Any) -> tuple[float, float] | None:
    if isinstance(obj, dict):
        for lat_k, lon_k in (
            ("kCLLocationCodingKeyCoordinateLatitude", "kCLLocationCodingKeyCoordinateLongitude"),
            ("latitude", "longitude"),
            ("lat", "lon"),
            ("lat", "lng"),
        ):
            if lat_k in obj and lon_k in obj:
                pair = _valid_lat_lon(obj.get(lat_k), obj.get(lon_k))
                if pair is not None:
                    return pair
        for val in obj.values():
            if isinstance(val, (dict, list)):
                found = _find_coords_in_obj(val)
                if found is not None:
                    return found
    elif isinstance(obj, list):
        for item in obj:
            if isinstance(item, (dict, list)):
                found = _find_coords_in_obj(item)
                if found is not None:
                    return found
    return None


def _decode_location_blob(raw_val: Any) -> tuple[float, float] | None:
    if raw_val is None:
        return None
    if isinstance(raw_val, dict):
        return _find_coords_in_obj(raw_val)
    raw_bytes: bytes | None = None
    if isinstance(raw_val, bytes):
        raw_bytes = raw_val
    elif isinstance(raw_val, str) and raw_val.strip():
        text = raw_val.strip()
        if text.startswith("{"):
            try:
                return _find_coords_in_obj(json.loads(text))
            except Exception:
                return None
        try:
            raw_bytes = base64.b64decode(text, validate=False)
        except Exception:
            return None
    if not raw_bytes:
        return None
    # Apple's CPLAsset.locationEnc is a base64-encoded bplist00 NSKeyedArchiver CLLocation.
    if raw_bytes.startswith(b"bplist") or raw_bytes.lstrip().startswith(b"<?xml"):
        try:
            parsed = plistlib.loads(raw_bytes)
            return _find_coords_in_obj(parsed)
        except Exception:
            return None
    if raw_bytes.lstrip().startswith(b"{"):
        try:
            return _find_coords_in_obj(json.loads(raw_bytes.decode("utf-8", errors="ignore")))
        except Exception:
            return None
    return None


def _extract_location(asset_rec: Any, master_rec: Any) -> tuple[float | None, float | None]:
    for rec in (asset_rec, master_rec):
        if not rec:
            continue
        direct = _valid_lat_lon(
            _field_val(rec, "locationLatitude", None),
            _field_val(rec, "locationLongitude", None),
        )
        if direct is not None:
            return direct
        for field_name in ("locationEnc", "locationV2Enc"):
            decoded = _decode_location_blob(_field_val(rec, field_name, None))
            if decoded is not None:
                return decoded
    return (None, None)


def _decode_b64_text(raw: Any) -> str | None:
    if raw is None:
        return None
    if isinstance(raw, bytes):
        raw_bytes = raw
    elif isinstance(raw, str):
        try:
            raw_bytes = raw.encode("ascii")
        except UnicodeEncodeError:
            return raw
    else:
        return None
    try:
        return base64.b64decode(raw_bytes, validate=True).decode("utf-8")
    except Exception:
        try:
            return raw_bytes.decode("utf-8")
        except Exception:
            return None


# Longest runtime stored; anything above is a corrupt field, not a video.
MAX_VIDEO_DURATION_MS = 48 * 3600 * 1000


def _extract_duration_ms(asset_rec: Any) -> int:
    """Video runtime from CPLAsset ``duration`` (milliseconds, int or float); 0 if unknown."""
    raw = _field_val(asset_rec, "duration", None)
    if isinstance(raw, bool) or raw is None:
        return 0
    try:
        ms = float(raw)
    except (TypeError, ValueError):
        return 0
    if not math.isfinite(ms) or ms <= 0:
        return 0
    ms = int(round(ms))
    return ms if 0 < ms <= MAX_VIDEO_DURATION_MS else 0


# assets.media_kinds bits, one per sidebar media type (docs/architecture.md). The UI reads
# the same values; never renumber a bit, add new ones at the top.
MEDIA_VIDEO = 1 << 0
MEDIA_LIVE = 1 << 1
MEDIA_PORTRAIT = 1 << 2
MEDIA_PANORAMA = 1 << 3
MEDIA_TIMELAPSE = 1 << 4
MEDIA_SLOMO = 1 << 5
MEDIA_BURST = 1 << 6
MEDIA_SCREENSHOT = 1 << 7
MEDIA_ANIMATED = 1 << 8
# Bits only the master record or the catalog know; the asset-record backfill keeps them.
MEDIA_KINDS_NOT_FROM_ASSET = MEDIA_VIDEO | MEDIA_LIVE | MEDIA_ANIMATED
# Master itemType of GIFs, which iCloud's Animated smart album holds.
GIF_ITEM_TYPE = "com.compuserve.gif"

# CPLAsset assetSubtypeV2 values, read from the members of iCloud's own smart albums
# (Panoramas, Screenshots, Slo-mo, Time-lapse). Live Photos are 2, known already.
_SUBTYPE_KINDS = {1: MEDIA_PANORAMA, 3: MEDIA_SCREENSHOT, 100: MEDIA_SLOMO, 101: MEDIA_TIMELAPSE}
# Portrait has no subtype. Every member of iCloud's DEPTH (Portrait) smart album sampled had
# this bit of adjustmentRenderType set, and no non-member did (owner decision Q28).
_PORTRAIT_RENDER_BIT = 0x2


def _int_field(record: Any, name: str) -> int:
    raw = _field_val(record, name, None)
    if isinstance(raw, bool) or raw is None:
        return 0
    try:
        return int(raw)
    except (TypeError, ValueError):
        return 0


# The record fields the two functions below read. The backfill asks for no others: pyicloud
# rejects a whole response over one value it can't parse, and a batch that always fails
# would hold up its zone for good.
MEDIA_KIND_KEYS = ["assetSubtypeV2", "assetSubtype", "burstFlags", "adjustmentRenderType", "itemType"]


def _asset_record_kinds(asset_rec: Any) -> int:
    """The media_kinds bits a CPLAsset record carries on its own."""
    subtype = _int_field(asset_rec, "assetSubtypeV2") or _int_field(asset_rec, "assetSubtype")
    kinds = _SUBTYPE_KINDS.get(subtype, 0)
    if _int_field(asset_rec, "burstFlags"):
        kinds |= MEDIA_BURST
    if _int_field(asset_rec, "adjustmentRenderType") & _PORTRAIT_RENDER_BIT:
        kinds |= MEDIA_PORTRAIT
    return kinds


def _master_record_kinds(master_rec: Any) -> int:
    """The media_kinds bits a CPLMaster record carries."""
    item_type = str(_field_val(master_rec, "itemType", "") or "").strip().lower()
    return MEDIA_ANIMATED if item_type == GIF_ITEM_TYPE else 0


def _media_kinds(asset_rec: Any, master_rec: Any, item_type: str, is_live: bool) -> int:
    kinds = _asset_record_kinds(asset_rec) | _master_record_kinds(master_rec)
    if item_type == "video":
        kinds |= MEDIA_VIDEO
    if is_live:
        kinds |= MEDIA_LIVE
    return kinds


def _coerce_epoch_ms(val: Any) -> int:
    if val is None:
        return 0
    if isinstance(val, dt.datetime):
        try:
            return max(0, int(val.timestamp() * 1000))
        except (OSError, OverflowError, ValueError):
            return 0
    if isinstance(val, (int, float)):
        if not math.isfinite(val) or val <= 0:
            return 0
        # CloudKit timestamps are epoch ms (> 1e11); treat smaller positive values as seconds.
        return int(val) if val >= 100_000_000_000 else int(val * 1000)
    return 0


# The record fields _asset_details() reads, for the backfill to ask for nothing else.
# Listings and a delta's lookups name no fields, so iCloud returns them all.
DETAIL_KEYS = ["mediaMetaDataEnc", "keywordsEnc", "burstFlags", "viewCount", "playCount", "shareCount",
               "lastViewedDateEnc", "lastSharedDate"]
MAX_DETAIL_TEXT = 200  # characters kept of a camera name or a keyword


def _plist_field(record: Any, name: str) -> Any:
    """The object in a field holding a binary plist (base64, or bytes pyicloud decoded)."""
    raw = _field_val(record, name, None)
    try:
        return plistlib.loads(base64.b64decode(raw) if isinstance(raw, str) else raw) if raw else None
    except Exception:  # not a plist, or a broken one: the same as not sent
        return None


def _detail_text(raw: Any) -> str:
    return raw.replace("\0", "")[:MAX_DETAIL_TEXT] if isinstance(raw, str) else ""


def _detail_real(raw: Any) -> float | None:
    if isinstance(raw, bool) or not isinstance(raw, (int, float)):
        return None
    try:
        value = float(raw)
    except OverflowError:
        return None
    return value if math.isfinite(value) else None


def _detail_int(raw: Any) -> int:
    """A count or flag field; 0 for anything SQLite's INTEGER can't hold."""
    value = _detail_real(raw)
    return round(value) if value is not None and 0 < value < 2**63 else 0


def _asset_details(asset_rec: Any, master_rec: Any) -> AssetDetails:
    """The asset_details row of an asset and its master. Every field is optional, and one
    that isn't as expected counts as not sent: details never cost the photo."""
    meta = _plist_field(master_rec, "mediaMetaDataEnc")
    exif, tiff, gps = (
        group if isinstance(meta, dict) and isinstance(group := meta.get(name), dict) else {}
        for name in ("{Exif}", "{TIFF}", "{GPS}")
    )
    iso = exif.get("ISOSpeedRatings")
    if isinstance(iso, list):
        iso = iso[0] if iso else None
    altitude = _detail_real(gps.get("Altitude"))
    if altitude is not None and gps.get("AltitudeRef") == 1:  # below sea level
        altitude = -abs(altitude)
    direction = _detail_real(gps.get("ImgDirection"))
    words = _plist_field(asset_rec, "keywordsEnc")
    words = words if isinstance(words, list) and all(isinstance(w, str) for w in words) else []
    keywords = [text for w in words if (text := _detail_text(w))]
    viewed = _plist_field(asset_rec, "lastViewedDateEnc")
    if isinstance(viewed, dt.datetime):
        viewed = viewed.replace(tzinfo=dt.timezone.utc)  # plistlib's dates are UTC without saying so
    return AssetDetails(
        camera_make=_detail_text(tiff.get("Make")),
        camera_model=_detail_text(tiff.get("Model")),
        lens_model=_detail_text(exif.get("LensModel")),
        focal_length=max(0.0, _detail_real(exif.get("FocalLength")) or 0.0),
        focal_length_35mm=_detail_int(exif.get("FocalLenIn35mmFilm")),
        f_number=max(0.0, _detail_real(exif.get("FNumber")) or 0.0),
        exposure_time=max(0.0, _detail_real(exif.get("ExposureTime")) or 0.0),
        iso=_detail_int(iso),
        exposure_bias=_detail_real(exif.get("ExposureBiasValue")),
        altitude=altitude,
        direction=direction if direction is not None and 0 <= direction <= 360 else None,
        view_count=_detail_int(_field_val(asset_rec, "viewCount")),
        play_count=_detail_int(_field_val(asset_rec, "playCount")),
        share_count=_detail_int(_field_val(asset_rec, "shareCount")),
        last_viewed_epoch_ms=_coerce_epoch_ms(viewed) if isinstance(viewed, dt.datetime) else 0,
        last_shared_epoch_ms=_detail_int(_coerce_epoch_ms(_field_val(asset_rec, "lastSharedDate"))),
        burst_flags=_detail_int(_field_val(asset_rec, "burstFlags")),
        keywords=json.dumps(keywords, ensure_ascii=False) if keywords else "",
    )


# Bursts (029). The fields that reading them needs: for the functions below, and the master's name.
BURST_KEYS = ["burstId", "burstFlags", "isDeleted", "isExpunged", "isSparsePrivateRecord", "isFavorite", "isHidden", "masterRef"]


def _burst_id(asset_rec: Any) -> str:
    raw = _field_val(asset_rec, "burstId")
    return raw if isinstance(raw, str) else ""


class UnreadableRecord(CKErrorItem):
    """In the place of a record that pyicloud can't parse. Its type isn't called ``recordType``, as a reader
    that picks records by their type would take this for a whole one without its fields."""

    serverErrorCode: str = "UNREADABLE"  # iCloud has no such code
    kind: str = ""


def readable_records(records: Iterable[Any]) -> list[Any]:
    """The records of an answer as pyicloud parses them, each by itself: it refuses a whole answer for one
    that it can't parse (#974), which is an UnreadableRecord here."""
    parsed: list[Any] = []
    for raw in records:
        try:
            parsed += CKLookupResponse.model_validate({"records": [raw]}).records
        except ValidationError:
            values = raw if isinstance(raw, dict) else {}
            name, kind, code = (value if isinstance(value := values.get(key), str) else None
                                for key in ("recordName", "recordType", "serverErrorCode"))
            # An error entry stays one: a throttle means to ask again, not to pass the record over.
            parsed.append(CKErrorItem(recordName=name, serverErrorCode=code) if code else
                          UnreadableRecord(recordName=name, kind=kind or "", reason=_why_unreadable(raw)))
    return parsed


def _why_unreadable(raw: Any) -> str:
    """Which part of the record pyicloud can't parse, without what it holds."""
    fields = raw.get("fields") if isinstance(raw, dict) else None
    each = [(f"{name}: ", {**raw, "fields": {name: value}}) for name, value in fields.items()] \
        if isinstance(fields, dict) else []
    for field, record in [*each, ("", raw)]:  # an error in a field doesn't say which one it is
        try:
            CKRecord.model_validate(record)
        except ValidationError as exc:
            return field + str(exc.errors(include_url=False, include_context=False, include_input=False)[0]["msg"])
    return ""


def _burst_frames(records: Iterable[Any]) -> dict[str, tuple[str, int]]:
    """``asset_id -> (burst_id, burst_flags)`` of these records that are photos of a burst: none that is
    deleted, nor the Personal Library's stand-in for a Shared Library photo (#793)."""
    return {rec.recordName: (burst_id, _detail_int(_field_val(rec, "burstFlags"))) for rec in records
            if getattr(rec, "recordType", None) == "CPLAsset" and not getattr(rec, "deleted", None)
            and (burst_id := _burst_id(rec))
            and not any(_field_val(rec, name) for name in ("isDeleted", "isExpunged", "isSparsePrivateRecord"))}


def _favorite_and_hidden(rec: Any) -> tuple[bool, bool]:
    return bool(_field_val(rec, "isFavorite", False)), bool(_field_val(rec, "isHidden", False))


def _is_deleted_burst_frame(rec: Any) -> bool:
    """Moved to Recently Deleted, or gone from there. Not a stand-in, as in _burst_frames()."""
    return (getattr(rec, "recordType", None) == "CPLAsset" and not getattr(rec, "deleted", None) and bool(_burst_id(rec))
            and bool(_field_val(rec, "isDeleted") or _field_val(rec, "isExpunged"))
            and not _field_val(rec, "isSparsePrivateRecord"))


FACE_CROP_FILE_KEY = "resFaceCropRes"
# People (019). The fields _person_row() and _face_crop_row() read; the backfill asks for no
# others, as MEDIA_KIND_KEYS.
PEOPLE_KEYS = ["personFullNameEnc", "displayName", "personType", "verifiedType", "detectionTypeEnc",
               "mergeTargetRef", "manualSortOrder", "personRef", "type", FACE_CROP_FILE_KEY,
               "resFaceCropFileSize", "resFaceCropFingerprint", "recordModificationDate"]


def _name_field(record: Any, name: str) -> str:
    """A name in an ENCRYPTED_BYTES field, which pyicloud hands over decoded from base64."""
    raw = _field_val(record, name, None)
    return _detail_text(raw.decode("utf-8", "replace")).strip() if isinstance(raw, bytes) else ""


def _reference_name(record: Any, name: str) -> str:
    return str(getattr(_field_val(record, name, None), "recordName", "") or "")


def _person_row(rec: Any) -> PersonRow:
    detection = _plist_field(rec, "detectionTypeEnc")
    return PersonRow(
        person_id=rec.recordName,
        full_name=_name_field(rec, "personFullNameEnc"),
        display_name=_name_field(rec, "displayName"),
        person_type=_int_field(rec, "personType"),
        verified_type=_int_field(rec, "verifiedType"),
        detection_type=detection if type(detection) is int else None,
        merge_target=_reference_name(rec, "mergeTargetRef"),
        manual_sort_order=_int_field(rec, "manualSortOrder"),
        modified_epoch_ms=_coerce_epoch_ms(_field_val(rec, "recordModificationDate")),
    )


def _face_crop_row(rec: Any) -> FaceCropRow:
    file = _field_val(rec, FACE_CROP_FILE_KEY, None)
    return FaceCropRow(
        crop_id=rec.recordName,
        person_id=_reference_name(rec, "personRef"),
        crop_type=_int_field(rec, "type"),
        checksum=str(getattr(file, "fileChecksum", None) or _field_val(rec, "resFaceCropFingerprint", "")),
        size_bytes=_int_field(rec, "resFaceCropFileSize") or getattr(file, "size", None) or 0,
        modified_epoch_ms=_coerce_epoch_ms(_field_val(rec, "recordModificationDate")),
    )


# The field of a CPLAsset record that _confirmed_faces() reads (020).
FACES_KEYS = ["faces"]
_VARINT, _FIXED64, _BYTES, _FIXED32 = 0, 1, 2, 5  # protobuf wire types


def _protobuf_fields(data: bytes) -> Iterator[tuple[int, int, bytes]]:
    """(field number, wire type, bytes of the value) of each field of a protobuf message.
    ValueError where it isn't one."""
    pos = 0

    def varint() -> int:
        nonlocal pos
        for start in range(pos, min(pos + 10, len(data))):
            if data[start] < 0x80:
                value = sum((byte & 0x7F) << (7 * i) for i, byte in enumerate(data[pos : start + 1]))
                pos = start + 1
                return value
        raise ValueError("a number without an end")

    while pos < len(data):
        tag = varint()
        number, wire = tag >> 3, tag & 7
        start = pos
        if wire == _VARINT:
            varint()
        elif wire in (_FIXED64, _FIXED32):
            pos += 8 if wire == _FIXED64 else 4
        elif wire == _BYTES:
            length = varint()
            start = pos
            pos += length
        else:
            raise ValueError(f"wire type {wire}")
        if not number or pos > len(data):
            raise ValueError("no field number, or cut short")
        yield number, wire, data[start:pos]


def _confirmed_faces(rec: Any) -> list[AssetFace]:
    """The faces of people in a CPLAsset record's ``faces``: those somebody confirmed or corrected
    in Apple Photos (the format is in #695). Bytes that aren't such a message hold none."""
    raw = _field_val(rec, "faces", None)
    if not isinstance(raw, bytes):
        return []
    faces: list[AssetFace] = []
    try:
        for number, wire, message in _protobuf_fields(raw):
            if number != 2:  # 3 is a pet's face
                continue
            if wire != _BYTES:
                raise ValueError("a face that is no message")
            names = {1: "", 6: ""}
            numbers = {2: math.nan, 3: math.nan, 4: 0.0}  # centre x, centre y from the bottom, size
            for field, kind, value in _protobuf_fields(message):
                if field in names or field in numbers:
                    if kind != (_BYTES if field in names else _FIXED64):
                        raise ValueError(f"wire type {kind} in field {field} of a face")
                    if field in names:
                        names[field] = value.decode("utf-8")
                    else:
                        numbers[field] = struct.unpack("<d", value)[0]
            x, y, size = numbers.values()
            if names[1] and 0 <= x <= 1 and 0 <= y <= 1 and math.isfinite(size):
                faces.append(AssetFace(names[1], x, 1 - y, size, names[6]))
    except ValueError:  # UnicodeDecodeError is one
        return []
    return faces


def _extract_shared_asset_urls(asset: Any) -> dict[str, str]:
    """Extract lightweight {version: https_url} map from a Shared Stream PhotoAsset."""
    urls: dict[str, str] = {}
    versions = getattr(asset, "versions", None)
    if isinstance(versions, dict):
        for vname, vobj in versions.items():
            url = vobj.get("url") if isinstance(vobj, dict) else getattr(vobj, "url", None)
            if _is_safe_asset_url(url):
                urls[str(vname)] = str(url)
    return urls


# Zones of iCloud Shared Libraries, and the record in each that lists its members (028).
SHARED_LIBRARY_ZONES = "SharedSync"
SHARE_RECORD = "cloudkit.zoneshare"
# The field of a CPLAsset record that _contributors() reads.
CONTRIBUTORS_KEYS = ["contributors"]


def _contributors(asset_rec: Any) -> tuple[str, ...]:
    """Who added a Shared Library photo, by userRecordName; nearly always one."""
    refs = _field_val(asset_rec, "contributors", None)
    names = [ref.get("recordName") if isinstance(ref, dict) else getattr(ref, "recordName", None)
             for ref in (refs if isinstance(refs, list) else ())]
    return tuple(dict.fromkeys(name for name in names if isinstance(name, str) and name))


def _library_members(share: Any) -> tuple[list[LibraryMember], str]:
    """The members a Shared Library's share record lists, and the user's own id ("" if it doesn't
    say). Takes nothing else of it: it also has their email addresses, phone numbers and keys."""
    def user_id(participant: Any) -> str:
        return str(getattr(getattr(participant, "userIdentity", None), "userRecordName", None) or "")

    members = []
    for participant in getattr(share, "participants", None) or ():
        if user := user_id(participant):
            name = participant.userIdentity.nameComponents
            members.append(LibraryMember(user, _detail_text(getattr(name, "givenName", None)).strip(),
                                         _detail_text(getattr(name, "familyName", None)).strip()))
    return members, user_id(getattr(share, "currentUserParticipant", None))


def _parse_relation_record_name(record_name: str) -> tuple[str, str] | None:
    """Parse CloudKit CPLContainerRelation recordName '<itemId>-IN-<containerId>'."""
    sep = "-IN-"
    idx = record_name.find(sep)
    if idx <= 0 or idx + len(sep) >= len(record_name):
        return None
    return record_name[:idx], record_name[idx + len(sep) :]


# What _asset_to_row() takes from a photo's two records and iCloud has of every photo it is done
# with: a record without one of these isn't whole. iCloud leaves out a field that isn't set, so
# the absence of any other (a favorite's flag, a place) says nothing.
_ROW_FIELDS = {
    "CPLAsset": ("masterRef", "assetDate", "addedDate"),
    "CPLMaster": ("filenameEnc", "itemType", "resOriginalWidth", "resOriginalHeight", "resOriginalRes",
                  "resOriginalFingerprint", "resJPEGThumbRes", "resJPEGThumbFingerprint"),
}
# The master's other files whose checksum goes into the row. Not every photo has them, but one that
# comes without its fingerprint would leave the photo with the checksum of another file. (Of the
# videos the row takes no checksum: only that they are there.)
_ROW_FILES = {"CPLMaster": ("resOriginalAlt", "resJPEGMed"), "CPLAsset": ("resJPEGThumb", *_RENDERED_FILES["edited"])}


def _has_row_fields(rec: Any) -> bool:
    """Whether a photo can be stored from this asset or master; False for a record of another type."""
    kind = getattr(rec, "recordType", "")
    wanted = _ROW_FIELDS.get(kind, ())
    wanted += tuple(f"{file}Fingerprint" for file in _ROW_FILES.get(kind, ())
                    if _field_val(rec, f"{file}Res") is not None)
    if kind == "CPLAsset" and _field_val(rec, "adjustmentType") and not _rendered_key(rec, "display"):
        return False  # an edit without its files: only a lookup can tell whether iCloud has them
    return (bool(wanted) and not rec.deleted and getattr(rec, "serverErrorCode", None) is None
            and all(_field_val(rec, name) is not None for name in wanted))


def _asset_to_row(asset: Any, zone_name: str, source_id: str = "icloud") -> AssetRow:
    asset_rec = getattr(asset, "asset_record", None) or {}
    master_rec = getattr(asset, "master_record", None) or {}

    created = getattr(asset, "created", None) or getattr(asset, "asset_date", None)
    if isinstance(created, dt.datetime):
        capture_ms = int(created.timestamp() * 1000)
    else:
        raw_ms = _field_val(asset_rec, "assetDate", 0) or 0
        capture_ms = int(raw_ms)

    added = getattr(asset, "added_date", None)
    if isinstance(added, dt.datetime):
        added_ms = int(added.timestamp() * 1000)
    else:
        added_ms = capture_ms or int(time.time() * 1000)

    tz_offset = int(_field_val(asset_rec, "timeZoneOffset", 0) or 0)
    local_day = compute_local_day(capture_ms, tz_offset)

    dims = getattr(asset, "dimensions", None) or (0, 0)
    width = int(dims[0] or 0) if len(dims) >= 2 else 0
    height = int(dims[1] or 0) if len(dims) >= 2 else 0

    item_type = _normalize_item_type(getattr(asset, "item_type", "image"))
    is_fav, is_hidden = _favorite_and_hidden(asset_rec)
    is_deleted = bool(_field_val(asset_rec, "isDeleted", False))
    # Recently Deleted holds records that are deleted and not yet expunged (#24).
    in_recently_deleted = is_deleted and not _field_val(asset_rec, "isExpunged", False)
    # A TIMESTAMP, which pyicloud's typed records decode to a datetime. Only a badge reads
    # it, so anything that isn't a usable time is 0, never a reason to drop the record.
    expunge_ms = _coerce_epoch_ms(_field_val(asset_rec, "dateExpunged", 0))
    has_adj = bool(_field_val(asset_rec, "adjustmentType", None) or _field_val(asset_rec, "resJPEGFullRes", None))

    versions = getattr(asset, "versions", {}) or {}

    def _checksum(keys: tuple[str, ...]) -> str:
        for k in keys:
            if cs := _version_checksum(versions.get(k)):
                return cs
        return ""

    # For pyicloud movies, 'thumb'/'medium' are video streams; JPEG posters live under
    # 'thumb_image' and 'medium_image'.
    if item_type == "video":
        thumb_cs = _checksum(("thumb_image", "medium_image"))
        medium_cs = _checksum(("medium_image", "thumb_image"))
        edited_cs = medium_cs
    else:
        thumb_cs = _checksum(("thumb",))
        medium_cs = _checksum(("medium",))
        edited_cs = _checksum(("alternative", "medium", "original"))
    orig_cs = _checksum(("original",))
    edited_cs = _rendered_key(asset_rec, "display") or edited_cs

    asset_id = str(getattr(asset, "asset_id", None) or getattr(asset, "id", ""))
    master_id = str(getattr(asset, "master_id", None) or asset_id)

    is_live = bool(getattr(asset, "is_live_photo", False)) or (
        item_type == "image"
        and (
            _field_val(master_rec, "resOriginalVidComplRes", None) is not None
            or _field_val(master_rec, "resOriginalVidComplFileType", None) is not None
            or bool(_field_val(asset_rec, "vidComplDurValue", 0))
        )
    )

    lat, lon = _extract_location(asset_rec, master_rec)
    duration_ms = _extract_duration_ms(asset_rec) if item_type == "video" else 0
    media_kinds = _media_kinds(asset_rec, master_rec, item_type, is_live)

    return AssetRow(
        source_id=source_id,
        asset_id=asset_id,
        zone_name=zone_name,
        master_id=master_id,
        filename=str(getattr(asset, "filename", "") or ""),
        item_type=item_type,
        width=width,
        height=height,
        capture_epoch_ms=capture_ms,
        tz_offset_sec=tz_offset,
        local_day=local_day,
        added_epoch_ms=added_ms,
        is_favorite=is_fav,
        is_hidden=is_hidden,
        is_deleted=is_deleted,
        is_live_photo=is_live,
        has_adjustments=has_adj,
        thumb_checksum=thumb_cs,
        medium_checksum=medium_cs,
        edited_checksum=edited_cs,
        edited_thumb_checksum=_rendered_key(asset_rec, "thumb"),
        original_checksum=orig_cs,
        latitude=lat,
        longitude=lon,
        duration_ms=duration_ms,
        media_kinds=media_kinds,
        in_recently_deleted=in_recently_deleted,
        expunge_epoch_ms=int(expunge_ms),
        # Shared Albums' records have none of these fields.
        details=_asset_details(asset_rec, master_rec) if source_id == "icloud" else None,
        contributors=(None if source_id != "icloud"
                      else _contributors(asset_rec) if zone_name.startswith(SHARED_LIBRARY_ZONES) else ()),
        burst_id=_burst_id(asset_rec) if source_id == "icloud" else "",
    )


def _cache_plan_for_info(asset_id: str, tier: str, info: dict[str, Any]) -> tuple[str, str, tuple[str, ...]]:
    filename = str(info.get("filename") or "")
    source_id = str(info.get("source_id") or "icloud")
    is_video = _normalize_item_type(info.get("item_type")) == "video"

    if tier in ("thumb", "preview_source"):
        cache_key = str(info.get("thumb_checksum") or f"{source_id}|{asset_id}")
        ext = "jpg"
        # Never fall back to "original" for thumbnails (avoids caching multi-MB originals as thumbs).
        candidate_versions = ("thumb_image", "medium_image") if is_video else ("thumb", "medium")
    elif tier == "display":
        cache_key = str(info.get("edited_checksum") or f"{source_id}|{asset_id}")
        ext = "jpg"
        candidate_versions = ("medium_image", "thumb_image") if is_video else ("alternative", "medium", "original", "thumb")
    elif tier == "edited":
        cache_key = str(info.get("edited_checksum") or f"{source_id}|{asset_id}")
        ext = "jpg"
        # Should it no longer be edited: as for display, since the original may be a HEIC or RAW, which the app
        # can't always convert.
        candidate_versions = ("medium_image", "thumb_image") if is_video else ("alternative", "medium", "original")
    elif tier == "video":
        cache_key = f"{source_id}|{asset_id}"
        if is_video:
            suffix = Path(filename).suffix.lstrip(".").lower()
            ext = suffix if suffix in ("mp4", "mov", "m4v", "mkv", "webm") else "mp4"
            candidate_versions = ("medium", "original", "thumb")
        else:
            ext = "mov"
            candidate_versions = ("original_video", "medium_video", "thumb_video")
    else:
        cache_key = str(info.get("original_checksum") or f"{source_id}|{asset_id}")
        ext = Path(filename).suffix.lstrip(".") or ("mov" if is_video else "heic")
        # A failed download of the original never stores another version under its checksum:
        # `chitra export` takes that entry as proof that the file is the original.
        candidate_versions = ("original",) if info.get("original_checksum") else ("original", "alternative", "medium")

    return cache_key, ext, candidate_versions
