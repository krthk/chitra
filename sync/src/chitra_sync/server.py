"""JSON-lines sidecar daemon (`chitra-sync serve`) for Chitra."""

from __future__ import annotations

import base64
import collections
import contextlib
import dataclasses
import datetime as dt
import gc
import hashlib
import heapq
import itertools
import json
import math
import os
import plistlib
import shutil
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Callable, Iterable, TextIO
from urllib.parse import parse_qs, urlencode, urljoin, urlparse

import requests
from pyicloud import PyiCloudService
from pyicloud.common.cloudkit.errors import status_of
from pyicloud.common.cloudkit.models import CKZoneChangesZoneReq, CKZoneID, CKZoneIDReq
from pyicloud.exceptions import (
    PyiCloud2FARequiredException,
    PyiCloudAccountLockedException,
    PyiCloudAPIResponseException,
    PyiCloudAuthRequiredException,
    PyiCloudConnectionException,
    PyiCloudException,
    PyiCloudFailedLoginException,
    PyiCloudPCSTimeoutException,
    PyiCloudSecurityKeyException,
    PyiCloudSecurityKeyTimeoutException,
    PyiCloudServiceNotActivatedException,
    PyiCloudTrustedDevicePromptException,
    PyiCloudTrustedDeviceVerificationException,
)
from pyicloud.services.photos.constants import AlbumTypeEnum, DirectionEnum, SmartAlbumEnum
from pyicloud.services.photos.exceptions import PhotosAuthError, PhotosRateLimited
from pyicloud.services.photos.service import PhotoAsset, PhotoLibrary, SmartPhotoAlbum

from .db import (
    ALBUM_RELATIONS_ZONE_KEY,
    CACHE_TIER_DIRS,
    AlbumMemberRow,
    AlbumRow,
    AssetDetails,
    AssetRow,
    FaceCropRow,
    PersonRow,
    SyncDatabase,
    ZoneState,
    compute_local_day,
    face_crop_rel_path,
    sharded_rel_path,
)
from .probe import (
    _discover_libraries,
    _ensure_private_dir,
    authenticate_with_password,
    clear_saved_apple_id,
    load_saved_apple_id,
    reuse_cached_session,
    save_apple_id,
)
from .redact import redact_email, redact_text
from .sessionguard import SessionGuard
from .uploads import PERSONAL_ZONE, Uploader
from .writes import (
    ALBUM_ADD_BATCH, ASSET_WRITE_BATCH, NOT_ACKNOWLEDGED, RETRYABLE_RECORD_ERRORS, UNAVAILABLE, add_batch_to_album,
    album_title_ok, busy_code, create_album, update_assets,
)

# Immediately prefetch thumbnails for the newest items as the first crawl page arrives
# so the initial viewport fills right away while older years backfill in the background.
EAGER_THUMB_PREFETCH = 80
CRAWL_PAGE_SIZE = 100
DB_COMMIT_BATCH_SIZE = 200
LOOKUP_BATCH_ASSETS = 25
PINNED_HEAD_ASSET_LIMIT = 80
MAX_LIVE_ASSET_CACHE = 200
MAX_SHARED_STREAM_URL_CACHE = 12000
SHARED_STREAM_CRAWL_PAGE_SIZE = 50  # _get_photos_at multiplies by 2 -> 100 items/request
SHARED_STREAM_RESOLVE_WINDOW = 50   # 100 items per targeted webgetassets window
USER_ALBUMS_SYNC_SENTINEL = "PrimarySync:AlbumMembers"
# "<zone>:RecentlyDeleted" is done while the catalog agrees with a complete listing of the
# zone's Recently Deleted and nothing has changed in the zone since (#24).
RECENTLY_DELETED_SENTINEL_SUFFIX = ":RecentlyDeleted"
ALBUM_RELATIONS_FLUSH_PAGES = 5
SHARED_STREAM_SYNC_SENTINEL = "SharedStream:v2"
GC_COLLECT_EVERY_PAGES = 20
THUMB_DOWNLOAD_WORKERS = 6
VIEWER_DOWNLOAD_WORKERS = 2
DOWNLOAD_WORKERS = THUMB_DOWNLOAD_WORKERS + VIEWER_DOWNLOAD_WORKERS
STREAM_CHUNK_BYTES = 262144
SYNC_PROGRESS_MIN_INTERVAL_SEC = 0.8
ASSET_PROGRESS_MIN_INTERVAL_SEC = 0.25
# Sync Protocol version this sidecar speaks (docs/sync-protocol.md). Versions only add
# events, commands and fields, so a peer on an older version keeps working.
PROTOCOL_VERSION = 16
# All that `serve --downloads-only` does. No sign-in and no code: what needs the user waits for
# the app. No sync and no write to iCloud either.
DOWNLOADS_ONLY_COMMANDS = frozenset({"hello", "auth_resume", "fetch_assets", "cancel_fetches", "asset_link", "shutdown"})
LINK_NO_SESSION = "offline or signed out of iCloud"  # why an asset_link has none
# The iCloud writes the UI can offer, in the order of the `capabilities` event.
ASSET_WRITE_MAX = 500  # photos one set_favorite or delete_asset takes; the UI offers no more
ALBUM_ADD_MAX = 500  # photos one album_add takes; the UI never proposes more
CAPABILITY_KEYS = ("canFavorite", "canHide", "canDelete", "canUpload", "canAlbums")
# Which writes this sidecar has a command for. A capability is only ever reported true
# for a write it can actually perform (favorite #23, single-asset delete #24, upload #236,
# adding uploads to an album #237; hide remains unavailable).
WRITE_SUPPORT: dict[str, bool] = {key: key in ("canFavorite", "canDelete", "canUpload", "canAlbums")
                                  for key in CAPABILITY_KEYS}

# F0.8b scale limits (measured with sync/tests/scale_harness.py at 300k assets).
# Each crawl page after the first starts this many ranks before the last one stored,
# so a page that does not reach back to the stored frontier proves rows moved up
# (remote deletions) and the crawl rewinds instead of skipping assets.
CRAWL_OVERLAP = 1
# Asset ids remembered for de-duplicating overlapping crawl pages (not the whole library).
CRAWL_SEEN_WINDOW = 1000
# Gap rewinds allowed per crawl before alignment checks stop (guards against a
# remote ordering that isn't by capture date causing endless re-fetches).
CRAWL_MAX_REWINDS = 64
# changes/zone: changed assets resolved, converted and upserted per step, and
# tombstones per write transaction. Memory and lock hold stay flat for any delta size.
CHANGES_APPLY_CHUNK = 500
TOMBSTONE_APPLY_CHUNK = 2000  # read per step; written TOMBSTONE_TXN_ROWS per transaction
# catalog_batch: the first change goes out at once, later ones are summed and sent at
# most this often, and anything pending is flushed before sync_progress goes idle.
CATALOG_BATCH_MIN_INTERVAL_SEC = 1.0
# Download queue: assets resolved via records/lookup ahead of the download workers.
# Must stay below MAX_LIVE_ASSET_CACHE, or resolved assets are evicted before use.
RESOLVE_AHEAD = 100
# A failed lookup is remembered this long so queued items for it fail fast.
RESOLVE_MISS_TTL_SEC = 10.0
# How long a download worker waits for the resolver before looking up on its own.
RESOLVE_WAIT_SEC = 30.0
# Rebuild the download heap once this many cancelled/superseded entries pile up.
QUEUE_COMPACT_MIN_STALE = 1024

# Priority tiers (lower integer = higher priority in PriorityQueue).
PRIO_VIEWER_OR_EXPORT = 0
PRIO_VIEWPORT_THUMB = 1
PRIO_EAGER_NEWEST = 2
PRIO_BACKGROUND = 3
PRIO_EXPORT = 4  # `chitra export`: like the read-ahead, but behind it and never dropped
# Tiers served by the viewer's own workers.
VIEWER_TIERS = ("display", "original", "video")
# Display downloads the viewer's read-ahead may have waiting or running at once. It never
# cancels them, so stepping quickly past photos that aren't on disk can't pile up more.
READ_AHEAD_DOWNLOADS = 2

# Video container brands under ISO BMFF 'ftyp' box (excludes HEIC/HEIF: heic/mif1/heix/msf1).
VIDEO_FTYP_BRANDS = (b"mp42", b"isom", b"iso2", b"mp41", b"qt  ", b"M4V ")


class _VideoInImageTierError(RuntimeError):
    """Raised when a video container stream is returned for a thumb/display image tier."""


class _ExpiredAssetUrlError(RuntimeError):
    """Raised when an asset CDN URL returns 401/403/410 (signed URL expired, retry via lookup)."""


class _AssetHttpError(RuntimeError):
    """Any other HTTP error to an asset GET."""

    def __init__(self, status: int) -> None:
        super().__init__(f"HTTP {status} on asset GET")
        self.http_status = status  # not `status`, which callers read as a CloudKit request's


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


def _request_validated_asset(
    session: Any,
    url: str,
    *,
    headers: dict[str, str] | None = None,
    timeout: tuple[int, int] = (15, 120),
    max_redirects: int = 5,
) -> Any:
    """GET an Apple CDN asset URL while validating scheme, host, and every redirect hop."""
    current = url
    for _ in range(max_redirects + 1):
        if not _is_safe_asset_url(current):
            raise ValueError("Rejected untrusted asset download URL")
        kwargs: dict[str, Any] = {"stream": True, "timeout": timeout, "allow_redirects": False}
        if headers is not None:
            kwargs["headers"] = headers
        resp = session.request_raw("GET", current, **kwargs)
        status = getattr(resp, "status_code", 200)
        if isinstance(status, int) and status in (301, 302, 303, 307, 308):
            resp_headers = getattr(resp, "headers", None) or {}
            location = resp_headers.get("Location") or resp_headers.get("location")
            close_fn = getattr(resp, "close", None)
            if callable(close_fn):
                close_fn()
            if not location:
                raise ValueError(f"HTTP {status} redirect without Location header")
            current = urljoin(current, str(location))
            continue
        return resp
    raise ValueError("Too many redirects on asset download")


def _configure_session_pool(api: Any) -> None:
    """Enlarge requests.Session connection pools so resolver + download workers don't contend."""
    session = getattr(api, "session", None)
    adapters = getattr(session, "adapters", None)
    if not isinstance(adapters, dict):
        return
    try:
        from requests.adapters import HTTPAdapter
    except Exception:
        return
    existing = adapters.get("https://")
    if existing is None or type(existing) is HTTPAdapter:
        try:
            session.mount("https://", HTTPAdapter(pool_connections=16, pool_maxsize=24))
        except Exception:
            pass


def _is_video_ftyp_header(hdr: bytes) -> bool:
    """Return True if the first 12 bytes identify an MP4/QuickTime video container."""
    return len(hdr) >= 12 and hdr[4:8] == b"ftyp" and hdr[8:12] in VIDEO_FTYP_BRANDS


def _all_photos(lib: Any) -> Any:
    """The library's All Photos album, built as pyicloud builds it, without the request.

    pyicloud's ``lib.all`` lists every album of the personal library first, folders
    included, only to find this one (#266). The album listing belongs to the album sync,
    where its failure costs the albums and not the photos.
    """
    if not isinstance(lib, PhotoLibrary):  # a stand-in, whose album costs nothing
        return lib.all
    spec = lib.SMART_ALBUMS[SmartAlbumEnum.ALL_PHOTOS]
    return SmartPhotoAlbum(lib, name=SmartAlbumEnum.ALL_PHOTOS, obj_type=spec.obj_type, list_type=spec.list_type,
                           direction=spec.direction, client=lib._client, zone_id=lib.zone_id,
                           query_filters=list(spec.query_filters) or None)


def _recently_deleted(lib: Any) -> Any:
    """The library's Recently Deleted album (CPLAssetAndMasterDeletedByExpungedDate), built
    like ``_all_photos`` without listing the albums; None for a stand-in without one."""
    if not isinstance(lib, PhotoLibrary):
        return getattr(lib, "recently_deleted", None)
    spec = lib.SMART_ALBUMS[SmartAlbumEnum.RECENTLY_DELETED]
    return SmartPhotoAlbum(lib, name=SmartAlbumEnum.RECENTLY_DELETED, obj_type=spec.obj_type,
                           list_type=spec.list_type, direction=spec.direction, client=lib._client,
                           zone_id=lib.zone_id, query_filters=list(spec.query_filters) or None)


def _make_zone_id_req(zone_id: Any, fallback_zone_name: str = "") -> CKZoneIDReq:
    if isinstance(zone_id, CKZoneIDReq):
        return zone_id
    if isinstance(zone_id, dict):
        return CKZoneIDReq(**zone_id)
    return CKZoneIDReq(zoneName=str(zone_id or fallback_zone_name))


def _records_gone(lib: Any, zone_name: str, names: list[str]) -> dict[str, bool]:
    """Whether iCloud says each record, looked up by name, is deleted or doesn't exist. Raises
    if the library can't look records up; a name without a clear answer (busy, say) is left out."""
    client = _all_photos(lib)._client
    zone_id = _make_zone_id_req(getattr(lib, "zone_id", None), fallback_zone_name=zone_name)
    gone: dict[str, bool] = {}
    per_request = 2 * LOOKUP_BATCH_ASSETS  # as many names as an asset lookup sends
    for start in range(0, len(names), per_request):
        response = client.lookup(record_names=names[start:start + per_request], zone_id=zone_id)
        for rec in getattr(response, "records", None) or ():
            name, error = str(getattr(rec, "recordName", "")), getattr(rec, "serverErrorCode", None)
            if (getattr(rec, "deleted", False) is True  # a tombstone
                    or error == "NOT_FOUND"
                    or _field_val(rec, "isDeleted", 0) or _field_val(rec, "isExpunged", 0)):
                gone[name] = True
            elif not error:
                gone[name] = False
    return gone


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


# People (019). They exist only in the Personal Library's zone, and no index lists them.
PEOPLE_RECORD_TYPES = ("CPLPerson", "CPLFaceCrop")
FACE_CROP_FILE_KEY = "resFaceCropRes"
# The fields the two functions below read; the backfill asks for no others, as MEDIA_KIND_KEYS.
PEOPLE_KEYS = ["personFullNameEnc", "displayName", "personType", "verifiedType", "detectionTypeEnc",
               "mergeTargetRef", "manualSortOrder", "personRef", "type", FACE_CROP_FILE_KEY,
               "resFaceCropFileSize", "resFaceCropFingerprint", "recordModificationDate"]
# A people pass that fails to download this many crops stops there; a later sync goes on.
FACE_CROP_MAX_FAILURES = 3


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


def _parse_relation_record_name(record_name: str) -> tuple[str, str] | None:
    """Parse CloudKit CPLContainerRelation recordName '<itemId>-IN-<containerId>'."""
    sep = "-IN-"
    idx = record_name.find(sep)
    if idx <= 0 or idx + len(sep) >= len(record_name):
        return None
    return record_name[:idx], record_name[idx + len(sep) :]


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
    is_fav = bool(_field_val(asset_rec, "isFavorite", False))
    is_hidden = bool(_field_val(asset_rec, "isHidden", False))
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
            v = versions.get(k)
            if isinstance(v, dict):
                cs = v.get("checksum") or v.get("fileChecksum") or ""
                if cs:
                    return str(cs)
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
        original_checksum=orig_cs,
        resources_meta={},
        latitude=lat,
        longitude=lon,
        duration_ms=duration_ms,
        media_kinds=media_kinds,
        in_recently_deleted=in_recently_deleted,
        expunge_epoch_ms=int(expunge_ms),
        # Shared Albums' records have none of these fields.
        details=_asset_details(asset_rec, master_rec) if source_id == "icloud" else None,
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


@dataclasses.dataclass(slots=True)
class _Fetch:
    """Live state of one (asset_id, tier) download; dropped when it finishes or is cancelled."""

    gen: int
    prio: int
    active: bool = False
    cancelled: bool = False
    requeue_prio: int | None = None


class _WakingEvent(threading.Event):
    """An Event whose every set() and clear() wakes the waiters of ``conds``.

    The sidecar's idle threads wait on those conditions without a timeout, with this
    event in their predicate, so no stop or auth change can be missed. Never set or clear
    it while holding one of ``conds`` (``_dl_cond`` shares the non-reentrant _state_lock).
    """

    def __init__(self, *conds: threading.Condition) -> None:
        super().__init__()
        self._conds = conds

    def set(self) -> None:
        super().set()
        self._wake()

    def clear(self) -> None:
        super().clear()
        self._wake()

    def _wake(self) -> None:
        for cond in self._conds:
            with cond:
                cond.notify_all()


class _RecentIds:
    """A set that forgets the oldest ids beyond ``limit`` (bounded crawl de-duplication)."""

    def __init__(self, limit: int) -> None:
        self._limit = max(1, limit)
        self._order: collections.deque[str] = collections.deque()
        self._set: set[str] = set()

    def __contains__(self, item: str) -> bool:
        return item in self._set

    def __len__(self) -> int:
        return len(self._set)

    def add(self, item: str) -> None:
        if item in self._set:
            return
        self._set.add(item)
        self._order.append(item)
        while len(self._order) > self._limit:
            self._set.discard(self._order.popleft())


def _is_auth_error(exc: Exception) -> bool:
    # pyicloud wraps every request error, so a bare one comes from reading a download's
    # body. Its text holds byte counts ("IncompleteRead(4014 bytes read...") that look like a 401.
    if isinstance(exc, (_ExpiredAssetUrlError, requests.RequestException)):
        return False
    if isinstance(exc, (PyiCloudAuthRequiredException, PhotosAuthError)):
        return True
    # The HTTP status before pyicloud's text, which says "Authentication required for Account."
    # for a 409, 421 or 500 alike. CloudKit's 409 is a busy zone or a conflicting write (#267),
    # and a 5xx a failure of Apple's servers (#314): neither is the session.
    status = getattr(exc, "status", None)
    if status is None and isinstance(exc, PyiCloudAPIResponseException):
        status = status_of(exc)  # a request outside the Photos client: the session's own error
    if status == 409 or (isinstance(status, int) and status >= 500) or busy_code(exc):
        return False
    msg = str(exc).lower()
    return "401" in msg or "authentication" in msg or "unauthorized" in msg


def _is_refusal(exc: Exception) -> bool:
    """iCloud refused the session a request went out under: expired, or blocked by ADP."""
    return isinstance(exc, PyiCloudPCSTimeoutException) or _is_auth_error(exc)


def _sync_error_text(exc: Exception, *, retried: bool = True) -> str:
    """What a sync error tells the user. pyicloud words a 409 or 5xx as "Authentication required",
    so a server or busy error gets our wording (#337); any other error keeps its own text.
    `retried`: whether the next sync runs the operation again."""
    status = getattr(exc, "status", None)
    if status is None and isinstance(exc, PyiCloudAPIResponseException):
        status = status_of(exc)
    if status == 409 or (isinstance(status, int) and status >= 500):
        again = " Chitra will try again at the next sync." if retried else ""
        return f"iCloud had a server problem ({status}).{again}"
    return str(exc)


# Who a request goes out as: an open session and the sign-in claim it opened under. Work
# captures it when it starts, so a refusal is held against that session, not a newer one.
Session = tuple[Any, "SessionGuard | None"]


def _account_id(api: Any) -> str:
    """Who is signed in: a digest of Apple's account number (dsid), or "" if it isn't known.

    The dsid never changes, unlike the Apple ID. The digest keeps it out of a catalog that
    someone copies into a bug report; it is an identifier, not a secret.
    """
    dsid = ((getattr(api, "data", None) or {}).get("dsInfo") or {}).get("dsid")
    return hashlib.sha256(f"chitra:{dsid}".encode()).hexdigest() if dsid else ""


def _is_transient_error(exc: Exception) -> bool:
    """iCloud was unreachable, overloaded or throttling: says nothing about our sync token."""
    status = getattr(exc, "status", None)
    return (
        isinstance(exc, PhotosRateLimited)
        or busy_code(exc) is not None
        # CloudKit's 409 is a busy or conflicting zone, never a stale token (that is a 400).
        or status == 409
        or (isinstance(status, int) and status >= 500)
        # pyicloud reports "no answer at all" as a PhotosApiError without a status.
        or isinstance(exc.__cause__, (requests.ConnectionError, requests.Timeout))
    )


class SyncServer:
    """Line-oriented JSON-RPC daemon bridging C++ SyncBridge to iCloud Photos.

    One instance serves one signed-in session. Sign-out retires it, with all its workers,
    locks and caches, and a new instance takes the next command (``_do_sign_out``), so a
    request that never returns can't hold up or leak into the next sign-in.
    """

    def __init__(
        self,
        *,
        db_path: Path,
        cache_dir: Path,
        session_dir: Path,
        in_stream: TextIO = sys.stdin,
        out_stream: TextIO = sys.stdout,
        err_stream: TextIO = sys.stderr,
        service_factory: Callable[..., Any] | None = None,
        load_apple_id_fn: Callable[[], str | None] | None = None,
        save_apple_id_fn: Callable[[str], Any] | None = None,
        clear_apple_id_fn: Callable[[], Any] | None = None,
        previous: SyncServer | None = None,
        downloads_only: bool = False,
    ) -> None:
        # For a command while the app isn't running (#500): see DOWNLOADS_ONLY_COMMANDS.
        self._downloads_only = downloads_only
        self.db = SyncDatabase(db_path)
        self.cache_dir = cache_dir
        self.cache_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.session_dir = session_dir
        _ensure_private_dir(self.session_dir)

        self._in = in_stream
        self._out = out_stream
        self._err = err_stream
        self._factory = service_factory or PyiCloudService
        self._load_apple_id = load_apple_id_fn or (lambda: load_saved_apple_id(session_dir))
        self._save_apple_id = save_apple_id_fn or (lambda apple_id: save_apple_id(apple_id, session_dir))
        self._clear_apple_id = clear_apple_id_fn or (lambda: clear_saved_apple_id(session_dir))

        # Shared with the instance this one replaces: they write to the same streams.
        self._out_lock = previous._out_lock if previous else threading.Lock()
        self._retired = False
        self._session_guard: SessionGuard | None = None
        self._api_guard: SessionGuard | None = None  # the claim the open session (_api) signed in under
        self._state_lock = threading.Lock()
        self._lib_lock = threading.RLock()  # libraries_open holds it around _ensure_libraries
        # The resolver waits on _resolve_cond; download workers and uploads on _dl_cond.
        self._resolve_cond = threading.Condition()
        self._dl_cond = threading.Condition(self._state_lock)
        self._stop_event = _WakingEvent(self._resolve_cond, self._dl_cond)
        self._auth_ready = _WakingEvent(self._resolve_cond, self._dl_cond)
        self._video_lock = threading.Lock()
        self._video_generation = 0
        self._video_stream: Any = None
        self._video_pending: tuple[str, Any, int] | None = None
        self._video_resolver: threading.Thread | None = None
        # asset_link requests not answered yet, the one being looked up first.
        self._link_lock = threading.Lock()
        self._link_requests: collections.deque[dict[str, Any]] = collections.deque()
        self._link_worker: threading.Thread | None = None
        # The UI's `icloud.writes` switch, sent with `hello`. Off until the UI turns it on.
        self._icloud_writes = previous._icloud_writes if previous else False
        self._favorite_lock = threading.Lock()
        self._asset_write_thread: threading.Thread | None = None
        self._discovery_thread: threading.Thread | None = None
        self._discovery_api: Any | None = None  # the session _discovery_thread was started for
        # A session opening and an older session's failure being reported take turns, so the
        # failure can't land after the new session's "authenticated" (see _discover_after_sign_in).
        self._session_lock = threading.Lock()
        self._asset_write_busy = False
        self._apply_thread: threading.Thread | None = None
        self._applying = False  # between the user's Apply and its answer
        self._held_announced = previous._held_announced if previous else (0, 0)  # what the UI knows of
        self._delta_read_to_end = False
        self._album_create_busy = False  # under _favorite_lock, like the other writes
        self._album_add_busy = False
        self._uploader = Uploader(self)
        # Confirmed writes during this sync override records fetched before the write.
        # Cleared before the next sync, whose fresh server reads are authoritative.
        self._favorite_overrides: dict[tuple[str, str], bool] = {}
        self._deleted_overrides: set[tuple[str, str]] = set()
        self._favorite_sync_active = False
        self._sync_thread: threading.Thread | None = None
        # `sync_stop` (the UI's Pause Sync) ends the running sync at its next checkpoint
        # without touching downloads. A `sync_start` that arrives while it winds down runs
        # once it has stopped (_sync_next_mode), so pause-then-resume is never dropped.
        self._sync_cancel = threading.Event()
        self._sync_running = False
        self._sync_next_mode: str | None = None
        # The running sync is done with the library and only backfills what older versions
        # didn't store: it gives way to a sync_start, queued the same way.
        self._sync_backfilling = False
        self._failed_face_crops: set[str] = set()  # not downloaded by an earlier people pass
        self._sync_paused = False  # the user paused library updates (sync_stop until sync_start)
        # The running sync's session, for _sync_lost_session and _sync_loop. Only the sync thread uses it.
        self._sync_session: Session = (None, None)

        self._api: Any = None  # the open session; set only by _open_session
        self._unverified_api: Any = None  # signed in, waiting for the 2FA code
        self._mismatched_api: Any = None  # signed in, but the library belongs to another account
        self._clearing = False
        self._apple_id: str = ""
        self._libraries: dict[str, Any] = {}
        self._shared_stream_lib: Any = None
        self._shared_stream_albums: dict[str, Any] = {}
        self._shared_stream_service: Any = None
        self._shared_stream_urls: collections.OrderedDict[str, dict[str, str]] = collections.OrderedDict()
        self._shared_album_locks: dict[str, threading.Lock] = {}

        # Separate pinned newest-300 asset dict so background crawl never evicts
        # newest viewport items from the bounded LRU _live_assets cache.
        self._pinned_head_assets: collections.OrderedDict[str, tuple[str, Any]] = collections.OrderedDict()
        self._live_assets: collections.OrderedDict[str, tuple[str, Any]] = collections.OrderedDict()

        # Batch resolver coordination for fetch_assets: the resolver looks up assets at the
        # head of the download queue (and any a worker is waiting for) in batched RPCs.
        self._resolve_wakeup = False
        self._awaiting: set[str] = set()
        self._resolving_assets: set[str] = set()
        self._batch_resolved_miss: dict[str, float] = {}

        # Coalesced catalog_batch counts (see CATALOG_BATCH_MIN_INTERVAL_SEC).
        self._batch_lock = threading.Lock()
        self._batch_pending = [0, 0, 0]
        self._batch_last_emit_mono = 0.0

        # Throttled sync_progress tracking.
        self._progress_lock = threading.Lock()
        self._last_progress_emit_mono: float = 0.0
        self._last_progress_phase: str = ""
        self._last_progress_zone: str = ""
        # What runs after the sync's idle, as background_progress told it last: phase, done, total.
        self._background: tuple[str, int, int] = ("", 0, 0)
        self._background_emit_mono: float = 0.0

        # Startup maintenance & one-time migrations.
        if previous is None:
            self._run_startup_migrations()

        # Priority download heaps of (prio, order_key, seq, asset_id, tier, gen). Each
        # (asset_id, tier) has at most one live _Fetch; heap entries whose gen no longer
        # matches it (cancelled, or superseded by a higher-priority request) are stale and
        # skipped, and the heaps are compacted when they pile up. Viewer/export tiers use
        # a dedicated heap and worker pool so thumbnail bursts never starve viewer loads.
        # All guarded by _state_lock / _dl_cond.
        self._dl_heap: list[tuple[int, int, int, str, str, int]] = []
        self._viewer_heap: list[tuple[int, int, int, str, str, int]] = []
        self._dl_seq = itertools.count()
        self._dl_gen = itertools.count(1)
        self._fetch_state: dict[tuple[str, str], _Fetch] = {}
        self._dl_active: collections.Counter[str] = collections.Counter()  # asset ids being downloaded
        self._dl_stale = 0

        self._resolve_thread = threading.Thread(
            target=self._resolve_worker_loop, name="chitra-resolver", daemon=True
        )
        self._resolve_thread.start()

        thumb_workers = max(1, min(THUMB_DOWNLOAD_WORKERS, DOWNLOAD_WORKERS))
        self._workers: list[threading.Thread] = []
        for idx in range(thumb_workers):
            t = threading.Thread(
                target=self._download_worker_loop,
                kwargs={"viewer_only": False},
                name=f"chitra-dl-{idx}",
                daemon=True,
            )
            t.start()
            self._workers.append(t)
        for idx in range(VIEWER_DOWNLOAD_WORKERS):
            t = threading.Thread(
                target=self._download_worker_loop,
                kwargs={"viewer_only": True},
                name=f"chitra-viewer-dl-{idx}",
                daemon=True,
            )
            t.start()
            self._workers.append(t)

    def _run_startup_migrations(self) -> None:
        """Log a schema upgrade and sweep orphan temps.

        Schema and data migrations run in SyncDatabase via chitra_sync.schema.
        """
        mig = self.db.migration
        if mig.migrated:
            self._log(
                f"Catalog schema v{mig.from_version} -> v{mig.to_version} "
                f"(applied {list(mig.applied)}, backup {mig.backup_path})"
            )
        if self._downloads_only:  # the walk takes seconds in a large cache: the app's next start does it
            return
        try:
            swept = 0
            for root, _dirs, files in os.walk(self.cache_dir):
                for name in files:
                    if name.startswith(".chitra_"):
                        try:
                            os.unlink(os.path.join(root, name))
                            swept += 1
                        except OSError:
                            pass
            if swept:
                self._log(f"Swept {swept} orphaned temporary cache files")
        except Exception as exc:
            self._log(f"Orphan temp sweep error: {exc}")

    def _emit(self, payload: dict[str, Any]) -> None:
        line = json.dumps(payload, separators=(",", ":"))
        with self._out_lock:
            if self._retired:
                return
            self._out.write(line + "\n")
            self._out.flush()

    def _emit_sync_progress(
        self,
        zone: str,
        synced: int,
        total: int,
        phase: str,
        *,
        force: bool = False,
    ) -> None:
        now = time.monotonic()
        with self._progress_lock:
            phase_changed = phase != self._last_progress_phase or zone != self._last_progress_zone
            if not force and not phase_changed and (now - self._last_progress_emit_mono) < SYNC_PROGRESS_MIN_INTERVAL_SEC:
                return
            self._last_progress_emit_mono = now
            self._last_progress_phase = phase
            self._last_progress_zone = zone
        self._emit({
            "event": "sync_progress",
            "zone": zone,
            "synced": synced,
            "total": total,
            "phase": phase,
        })
        if phase != "idle":  # after it, so that the UI doesn't show nothing running in between
            self._end_background()

    def _begin_background(self, phase: str, zones: Iterable[tuple[str, int]] = ()) -> None:
        """Tell the UI that a pass after the sync starts. ``zones``: what it goes through, each
        with the rowid it is at, for the count."""
        # With a sync queued, the pass gives way at once. If it is the first, it is shown until that
        # sync's first phase all the same, or nothing would seem to run until then.
        if self._sync_stopping() or (self._sync_next_mode is not None and self._background[0]):
            return
        counts = [self.db.count_assets_to(zone_name, rowid) for zone_name, rowid in zones]
        self._emit_background((phase, sum(done for done, _ in counts), sum(total for _, total in counts)))

    def _step_background(self, count: int) -> None:
        phase, done, total = self._background
        self._background = (phase, min(done + count, total), total)
        if count and time.monotonic() - self._background_emit_mono >= SYNC_PROGRESS_MIN_INTERVAL_SEC:
            self._emit_background(self._background)

    def _end_background(self) -> None:
        if self._background[0]:
            self._emit_background(("", 0, 0))

    def _emit_background(self, background: tuple[str, int, int]) -> None:
        self._background = background
        self._background_emit_mono = time.monotonic()
        phase, done, total = background
        self._emit({"event": "background_progress", "phase": phase, "done": done, "total": total})

    def _emit_auth_state(self, payload: dict[str, Any]) -> None:
        """Emits an auth_state transition, then the capabilities it leaves the UI with."""
        self._emit(payload)
        self._emit_capabilities()

    def capabilities(self) -> dict[str, bool]:
        """What the UI may offer right now: the `icloud.writes` switch, combined with a
        usable session (signed in, not expired, offline or ADP-blocked) and a write
        command this sidecar implements. Albums also need the opened Personal library to
        take a new album, so the UI never offers one that can only fail."""
        usable = self._icloud_writes and self._auth_ready.is_set()
        caps = {key: bool(usable and WRITE_SUPPORT.get(key, False)) for key in CAPABILITY_KEYS}
        caps["canAlbums"] = caps["canAlbums"] and self._albums_creatable()
        return caps

    def _albums_creatable(self) -> bool:
        """pyicloud's own check on the Personal library, once opened: makes no request."""
        return getattr(self._personal_library(), "correlated_album_creation_available", False) is True

    def _personal_library(self) -> Any | None:
        """The opened Personal library, if any. A failed private listing still opens the shared ones."""
        with self._state_lock:
            libs = list(self._libraries.values())
        return next((lib for lib in libs if (getattr(lib, "zone_id", None) or {}).get("zoneName") == PERSONAL_ZONE),
                    None)

    def _emit_capabilities(self) -> None:
        self._emit({"event": "capabilities", **self.capabilities()})

    def _emit_adp_blocked(self) -> None:
        self._auth_ready.clear()
        self._emit_auth_state({"event": "auth_state", "state": "adp_blocked", "apple_id": self._apple_id,
                               "hint": "Advanced Data Protection blocked Photos web access.",
                               "hint_code": "adp_blocked"})

    def _emit_session_expired(self) -> None:
        self._auth_ready.clear()
        self._emit_auth_state({"event": "auth_state", "state": "session_expired", "apple_id": self._apple_id, "hint": ""})

    def _log(self, message: str) -> None:
        with self._out_lock:
            if self._retired:
                return
            self._err.write(redact_text(message) + "\n")
            self._err.flush()

    def _cache_live_asset(self, asset_id: str, zone_name: str, asset: Any, *, pin: bool = False) -> None:
        with self._state_lock:
            self._batch_resolved_miss.pop(asset_id, None)
            if pin or asset_id in self._pinned_head_assets:
                self._pinned_head_assets[asset_id] = (zone_name, asset)
                self._pinned_head_assets.move_to_end(asset_id)
                while len(self._pinned_head_assets) > PINNED_HEAD_ASSET_LIMIT:
                    self._pinned_head_assets.popitem(last=False)
            self._live_assets[asset_id] = (zone_name, asset)
            self._live_assets.move_to_end(asset_id)
            while len(self._live_assets) > MAX_LIVE_ASSET_CACHE:
                self._live_assets.popitem(last=False)

    def _get_cached_live_asset(self, asset_id: str) -> tuple[str, Any] | None:
        with self._state_lock:
            pinned = self._pinned_head_assets.get(asset_id)
            if pinned is not None:
                return pinned
            found = self._live_assets.get(asset_id)
            if found is not None:
                self._live_assets.move_to_end(asset_id)
                return found
            return None

    def run_forever(self) -> int:
        server = self

        # Install a redacting thread exception hook so stray tracebacks never leak secrets.
        def _thread_excepthook(args: threading.ExceptHookArgs) -> None:
            server._log(f"Unhandled thread error in {args.thread}: {args.exc_type.__name__}: {args.exc_value}")

        prev_hook = threading.excepthook
        threading.excepthook = _thread_excepthook
        try:
            for raw_line in self._in:
                if server._stop_event.is_set():
                    break
                text = raw_line.strip()
                if not text:
                    continue
                try:
                    msg = json.loads(text)
                except json.JSONDecodeError as exc:
                    server._emit({"event": "error", "code": "protocol", "message": f"Invalid JSON: {exc}"})
                    continue
                if isinstance(msg, dict):
                    server = server.handle_command(msg) or server
        finally:
            threading.excepthook = prev_hook
            server.shutdown()
        return 0

    def shutdown(self) -> None:
        self._stop_event.set()  # wakes every idle wait
        self._fail_links()
        self._close_video()
        if self._sync_thread and self._sync_thread.is_alive():
            self._sync_thread.join(timeout=2.0)
        if self._resolve_thread.is_alive():
            self._resolve_thread.join(timeout=1.0)
        for t in self._workers:
            t.join(timeout=0.5)
        if self._asset_write_thread:
            self._asset_write_thread.join(timeout=2.0)
        if self._apply_thread:
            self._apply_thread.join(timeout=2.0)
        self._uploader.join(timeout=2.0)
        with self._favorite_lock:
            self.db.close()

    def handle_command(self, msg: dict[str, Any]) -> SyncServer | None:
        """Run one command. Returns the server that takes over, after sign_out and clear_library."""
        cmd = str(msg.get("cmd", ""))
        req_id = msg.get("id")

        if self._downloads_only and cmd not in DOWNLOADS_ONLY_COMMANDS:
            self._emit({"event": "error", "id": req_id, "code": "downloads_only",
                        "message": f"Not while only downloading: {cmd}"})
            return
        if cmd == "hello" and self._downloads_only:
            # Nothing the app's start does: no upload is queued again, no removal finished, no
            # deletion asked about.
            self._emit({"event": "hello", "id": req_id, "protocol": PROTOCOL_VERSION, "ok": True, "asset_links": True})
            return
        if cmd == "hello":
            # A v1 UI sends no icloud_writes, so writes stay off for it.
            self._icloud_writes = msg.get("icloud_writes") is True
            self._emit({"event": "hello", "id": req_id, "protocol": PROTOCOL_VERSION, "ok": True,
                        "video_streaming": True, "asset_links": True})
            self._emit_capabilities()
            self._uploader.announce()
            self._uploader.kick()
            if self._removal_marker.exists():  # Chitra closed before it was done
                self._start_removing_library(self._delete_session())
            elif self.db.held_deletions()[0]:
                self._announce_held_deletions(notify=True)
            return
        if cmd == "shutdown":
            self._stop_event.set()
            self._emit({"event": "shutdown", "id": req_id, "ok": True})
            return
        if cmd == "sign_out":
            return self._do_sign_out(remove_library=msg.get("remove_library") is True)
        if cmd == "clear_library":
            return self._do_clear_library()
        if self._clearing and cmd.startswith("auth_"):
            return  # the session that asked for it is waiting for the library
        if cmd == "open_video":
            self._close_video()
            with self._video_lock:
                self._video_pending = (str(msg.get("asset_id") or ""), msg.get("request_id"),
                                       self._video_generation)
                if self._video_resolver is None:
                    self._video_resolver = threading.Thread(target=self._resolve_video_loop,
                                                           daemon=True, name="chitra-video-resolve")
                    self._video_resolver.start()
            return
        if cmd == "close_video":
            self._close_video()
            return
        if cmd == "asset_link":
            self._queue_link(msg)
            return
        if cmd == "auth_resume":
            if self._removal_marker.exists():  # a removal that failed: the saved sign-in is to go too
                self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": "", "hint": ""})
                return
            apple_id = str(msg.get("apple_id") or "").strip().lower()
            threading.Thread(target=self._do_auth_resume, args=(apple_id,), daemon=True).start()
            return
        if cmd == "auth_login":
            apple_id = str(msg.get("apple_id") or "").strip().lower()
            password = str(msg.get("password") or "")
            threading.Thread(target=self._do_auth_login, args=(apple_id, password), daemon=True).start()
            return
        if cmd == "auth_2fa":
            code = str(msg.get("code") or "").strip()
            threading.Thread(target=self._do_auth_2fa, args=(code,), daemon=True).start()
            return
        if cmd in ("set_favorite", "delete_asset"):
            self._start_asset_write(msg)
            return
        if cmd == "deletions_apply":
            self._apply_deletions(msg.get("revision"))
            return
        if cmd == "album_create":
            self._start_album_create(msg)
            return
        if cmd == "album_add":
            self._start_album_add(msg)
            return
        if cmd == "upload":
            self._uploader.queue(msg)
            return
        if cmd == "upload_release":
            self._uploader.release(msg)
            return
        if cmd == "upload_retry":
            self._uploader.retry(msg)
            return
        if cmd == "upload_discard":
            self._uploader.discard(msg)
            return
        if cmd == "sync_start":
            mode = str(msg.get("mode") or "incremental")
            self._sync_paused = False
            self._start_sync(mode=mode)
            self._uploader.kick()  # window focus and R also move a queue that waited
            return
        if cmd == "sync_stop":
            self._sync_paused = True  # until the UI starts a sync again (Pause Sync)
            self._stop_sync()
            return
        if cmd == "libraries_open":
            self._open_libraries()
            return
        if cmd == "fetch_assets":
            tier = str(msg.get("tier") or "thumb")
            asset_ids = [str(x) for x in (msg.get("asset_ids") or []) if x]
            priority = str(msg.get("priority") or "normal")
            if priority == "high":
                prio = PRIO_VIEWER_OR_EXPORT if tier in VIEWER_TIERS else PRIO_VIEWPORT_THUMB
            elif priority == "export":
                if tier not in VIEWER_TIERS:
                    # Behind the thumbnails on screen, ahead of any backlog that isn't.
                    self._queue_fetches(tier=tier, asset_ids=asset_ids, priority=PRIO_EAGER_NEWEST,
                                        order_ms={aid: 1 << 62 for aid in asset_ids})
                    return
                prio = PRIO_EXPORT
            else:
                # Background thumbnails, and the viewer's neighbours read ahead (F1.2).
                prio = PRIO_BACKGROUND
            self._queue_fetches(tier=tier, asset_ids=asset_ids, priority=prio)
            return
        if cmd == "cancel_fetches":
            tier = str(msg.get("tier") or "thumb")
            asset_ids = [str(x) for x in (msg.get("asset_ids") or []) if x]
            self._cancel_fetches(tier=tier, asset_ids=asset_ids)
            return

        self._emit({"event": "error", "id": req_id, "code": "unknown_cmd", "message": f"Unknown command: {cmd}"})

    def _queue_link(self, msg: dict[str, Any]) -> None:
        """asset_link: every request gets exactly one answer. The link itself is never logged."""
        asset_id = str(msg.get("asset_id") or "")
        info = self.db.lookup_asset_zone(asset_id)
        source_id = str((info or {}).get("source_id") or "icloud")
        request = {"event": "asset_link", "source_id": source_id, "asset_id": asset_id,
                   "request_id": msg.get("request_id")}
        if info is None:
            self._emit({**request, "error": "no such photo"})
        elif source_id == "icloud_shared":
            self._emit({**request, "error": "not available for Shared Albums"})
        elif self._stop_event.is_set() or not self._auth_ready.is_set():
            self._emit({**request, "error": LINK_NO_SESSION})
        else:
            with self._link_lock:
                self._link_requests.append(request)
                if self._link_worker is None:
                    self._link_worker = threading.Thread(target=self._answer_links, daemon=True, name="chitra-links")
                    self._link_worker.start()

    def _answer_links(self) -> None:
        while True:
            with self._link_lock:
                if not self._link_requests:
                    self._link_worker = None
                    return
                request = self._link_requests[0]
            answer = self._look_up_link(request["asset_id"])
            with self._link_lock:
                if self._link_requests and self._link_requests[0] is request:  # else _fail_links answered it
                    self._link_requests.popleft()
                    self._emit({**request, **answer})

    def _look_up_link(self, asset_id: str) -> dict[str, Any]:
        if self._stop_event.is_set() or not self._auth_ready.is_set():
            return {"error": LINK_NO_SESSION}
        session = self._current_session()
        try:
            # Always asked again: a cached link has less time left, or none.
            found = self._lookup_live_asset(asset_id, force_refresh=True)
            if found is None:
                return {"error": "iCloud could not be asked for it"}
            return _original_link(found[1]) or {"error": "iCloud lists no original for it"}
        except Exception as exc:
            self._report_refused(session, exc)
            self._log(f"Link lookup failed ({asset_id}): {type(exc).__name__}")  # its text could quote a link
            return {"error": LINK_NO_SESSION if _is_refusal(exc) else "iCloud could not be asked for it"}

    def _fail_links(self) -> None:
        """The session or the sidecar ends: answer whoever still waits for a link."""
        with self._link_lock:
            while self._link_requests:
                self._emit({**self._link_requests.popleft(), "error": LINK_NO_SESSION})

    def _close_video(self) -> None:
        with self._video_lock:
            self._video_generation += 1
            self._video_pending = None
            stream, self._video_stream = self._video_stream, None
        if stream is not None:
            stream.close()

    def _resolve_video_loop(self) -> None:
        while True:
            with self._video_lock:
                pending, self._video_pending = self._video_pending, None
                if pending is None or self._stop_event.is_set():
                    self._video_resolver = None
                    return
            self._prepare_video_stream(*pending)

    def _prepare_video_stream(self, asset_id: str, request_id: Any, generation: int) -> None:
        from .videostream import PlayableDownload, VideoStream  # Optional: no listener or imports at startup.

        info = self.db.lookup_asset_zone(asset_id) or {}
        source_id = str(info.get("source_id") or "icloud")

        def report(event: str, **extra: Any) -> None:
            with self._video_lock:
                if generation == self._video_generation and not self._stop_event.is_set():
                    self._emit({"event": event, "source_id": source_id, "asset_id": asset_id,
                                "request_id": request_id, **extra})

        try:
            found = self._lookup_live_asset(asset_id, wait_for_batch=False, tier="video")
            with self._video_lock:
                if generation != self._video_generation or self._stop_event.is_set():
                    return
            if found is None:
                raise RuntimeError("Video rendition unavailable")
            source = self._video_stream_source(found[1])
            if source is None:
                raise RuntimeError("Video streaming unavailable")
            cache_key, ext, _ = _cache_plan_for_info(asset_id, "video", info)
            rel_path = sharded_rel_path("video", cache_key, ext)
            target = self.cache_dir / rel_path

            def ready(size: int) -> bool:
                # A finished file is a valid cache entry whoever is watching.
                try:
                    self.db.record_cache_entry(cache_key, "video", rel_path, size)
                    self._emit({"event": "asset_ready", "source_id": source_id, "asset_id": asset_id,
                                "tier": "video", "cache_key": cache_key, "rel_path": rel_path})
                    return True
                except Exception as exc:
                    self._log(f"Video cache entry not recorded ({asset_id}): {exc}")
                    return False

            if target.is_file() and target.stat().st_size > 0:
                if not ready(target.stat().st_size):
                    report("video_stream_failed")  # the app falls back to fetch_assets
                return

            # The lookup cache can hold links that are already refused. Until the first answer
            # is accepted the link may be looked up again, once; after that it is fixed for the
            # life of the stream: bytes from a newly resolved link are never spliced into a
            # file that already has bytes. Called from the main and block download threads.
            source_lock = threading.Lock()
            state = {"source": source, "accepted": False, "refreshed": False}

            def open_range(byte_range: str) -> Any:
                with source_lock:
                    used = state["source"]
                response = self._request_video_range(used, byte_range)
                status = getattr(response, "status_code", 200)
                if status in (200, 206):  # an answer bytes will be taken from fixes the link
                    with source_lock:
                        state["accepted"] = True
                    return response
                if status not in (401, 403, 410):
                    return response  # e.g. a 503 the download retries: the link is still open to refresh
                with source_lock:
                    if state["accepted"]:
                        return response
                    newer = state["source"] if state["source"] is not used else None
                    lookup = newer is None and not state["refreshed"]
                    state["refreshed"] = state["refreshed"] or lookup
                if lookup:
                    try:
                        self._log(redact_text(f"Video link refused, looked up again ({asset_id})"))
                        refreshed = self._lookup_live_asset(asset_id, force_refresh=True, wait_for_batch=False,
                                                            tier="video")
                        newer = self._video_stream_source(refreshed[1]) if refreshed is not None else None
                    except Exception as exc:
                        self._log(redact_text(f"Video link lookup failed ({asset_id}): {exc}"))
                        newer = None
                    if newer is not None:
                        with source_lock:
                            state["source"] = newer
                if newer is None:
                    return response
                response.close()
                response = self._request_video_range(newer, byte_range)
                if getattr(response, "status_code", 200) in (200, 206):
                    with source_lock:
                        state["accepted"] = True
                return response

            def failed(reason: str) -> None:
                self._log(redact_text(f"Video stream failed ({asset_id}): {reason}"))
                report("video_stream_failed")

            with self._video_lock:
                # Under the lock so a download that fails at once reports after "ready".
                if generation == self._video_generation and not self._stop_event.is_set():
                    stream = VideoStream(PlayableDownload(open_range, target, ready, failed))
                    self._video_stream = stream
                    self._emit({"event": "video_stream_ready", "source_id": source_id,
                                "asset_id": asset_id, "request_id": request_id, "url": stream.url})
        except Exception as exc:
            self._log(redact_text(f"Video stream unavailable ({asset_id}): {exc}"))
            report("video_stream_failed")

    def _video_stream_source(self, asset: Any) -> tuple[str, Any] | None:
        """The (url, session) a video stream reads from, or None when the asset has none."""
        # Rendered clips preserve trims/slo-mo. Never silently select small quality.
        rendered = [(field, url) for field, url in self._adjusted_video_urls(asset)
                    if field in ("resVidMedRes", "resVidFullRes")]
        versions = getattr(asset, "versions", {}) or {}
        urls = [url for _, url in rendered if _is_safe_asset_url(url)]
        if not urls:
            urls = [str(versions[v]["url"]) for v in ("medium", "original")
                    if _is_safe_asset_url(versions.get(v, {}).get("url"))]
        session = getattr(getattr(asset, "_service", None), "session", None)
        return (urls[0], session) if urls and session is not None else None

    @staticmethod
    def _request_video_range(source: tuple[str, Any], byte_range: str) -> Any:
        url, session = source
        return _request_validated_asset(
            session, url, headers={"Range": byte_range, "Accept-Encoding": "identity"}, timeout=(15, 30))

    def _claim_session(self, api: Any) -> SessionGuard | None:
        """Make ``api`` the only session that may save itself; None once signed out."""
        guard = SessionGuard(api)
        # Under the session lock: an older session's discovery reports its failure before
        # anything this sign-in reports (needs_2fa, offline...), never after.
        with self._session_lock, self._state_lock:
            previous, self._session_guard = self._session_guard, guard
            self._unverified_api = self._mismatched_api = None
        if previous is not None:
            previous.supersede()
        if self._retired:
            guard.close()
            return None
        return guard

    def _retire(self) -> None:
        """Make everything this instance still does harmless, without waiting for requests."""
        self._fail_links()  # while it can still answer
        with self._out_lock:
            self._retired = True
        # The catalog goes first. A sync whose requests start failing would otherwise store
        # what it has and save a position past changes it never applied.
        self.db.close()
        self._stop_event.set()
        self._auth_ready.clear()
        with self._state_lock:
            guard = self._session_guard
            self._api = None
        if guard is not None:
            guard.close()
        self._close_video()

    def _successor(self) -> SyncServer:
        successor = SyncServer(
            db_path=self.db.db_path,
            cache_dir=self.cache_dir,
            session_dir=self.session_dir,
            in_stream=self._in,
            out_stream=self._out,
            err_stream=self._err,
            service_factory=self._factory,
            load_apple_id_fn=self._load_apple_id,
            save_apple_id_fn=self._save_apple_id,
            clear_apple_id_fn=self._clear_apple_id,
            previous=self,
        )
        # The retired sync can't report its own end any more.
        successor._emit_sync_progress("", 0, 0, "idle", force=True)
        successor._emit_background(("", 0, 0))
        # Nor what is left of an Apply that retiring cut short.
        if self._held_announced[0]:
            successor._announce_held_deletions(notify=self._applying)
        return successor

    def _open_session(self, api: Any, guard: SessionGuard | None, *, replace_library: bool = False) -> None:
        """Last step of every sign-in: go online, unless this library is someone else's.

        ``guard`` is the claim the sign-in started under; a newer sign-in has taken over if
        it isn't current any more, and this one opens nothing.
        """
        with self._session_lock:  # a newer sign-in claims the session before this, or after it
            with self._state_lock:
                if self._session_guard is not guard or self._retired:
                    return
            if self._downloads_only:  # recording the owner is the app's
                mine = self.db.library_open_to(_account_id(api))
            else:
                mine = self.db.claim_library(_account_id(api), redact_email(self._apple_id), replace=replace_library)
            if mine:
                try:  # a removal that failed must not resume on the library this sign-in fills
                    self._removal_marker.unlink(missing_ok=True)
                except OSError as exc:
                    self._emit({"event": "error", "code": "auth", "message": redact_text(f"Could not sign in: {exc}")})
                    self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": "", "hint": ""})
                    return
            with self._state_lock:
                self._api = api if mine else None
                self._api_guard = guard if mine else None
                self._mismatched_api = None if mine else api
                self._unverified_api = None
                self._libraries.clear()
                self._shared_stream_lib = None
                self._shared_stream_albums.clear()
                self._shared_stream_service = None
                self._shared_stream_urls.clear()
            if mine:
                self._auth_ready.set()
            else:
                self._auth_ready.clear()
            self._emit_auth_state({"event": "auth_state", "state": "authenticated" if mine else "account_mismatch",
                                   "apple_id": self._apple_id, "hint": ""})
        if mine and not self._downloads_only:  # a download or link opens the libraries itself
            self._uploader.kick()
            # canAlbums waits for the libraries, which a paused library never syncs to open.
            self._start_discovery()

    def _open_libraries(self) -> None:
        """libraries_open: while paused, focus and R open the Personal library a failed
        discovery left closed (#269). Nothing else: no sync, no progress, and the pause stays."""
        with self._state_lock:
            if self._api is None or not self._auth_ready.is_set():
                return
        if self._personal_library() is None:
            self._start_discovery(reopen=True)

    def _start_discovery(self, *, reopen: bool = False) -> None:
        """Open the libraries on a thread, unless one is already opening this session's."""
        with self._state_lock:
            running = self._discovery_thread
            if running is not None and running.is_alive() and self._discovery_api is self._api:
                return  # its result is this one's: focus twice, or focus just as sign-in opens
            discovery = threading.Thread(target=self._discover_after_sign_in, kwargs={"reopen": reopen},
                                         daemon=True, name="chitra-discovery")
            self._discovery_thread, self._discovery_api = discovery, self._api
            discovery.start()

    def _discover_after_sign_in(self, *, reopen: bool = False) -> None:
        """Open the libraries; a failure that ends the session ends it as a sync's would.

        ``reopen`` (libraries_open) lists them again, past the cached map, unless the Personal
        library is open or a sync, download or write is opening them: its result is this one's.
        """
        session = self._current_session()
        try:
            if not reopen:
                self._ensure_libraries()
            elif self._lib_lock.acquire(blocking=False):
                try:
                    if self._personal_library() is None:
                        self._ensure_libraries(force_refresh=True)
                finally:
                    self._lib_lock.release()
        except Exception as exc:
            if _is_refusal(exc):
                self._report_refused(session, exc)
            else:  # offline or a glitch: the next sync, write or libraries_open tries again
                self._log(f"Library discovery failed: {exc}")

    def _current_session(self) -> Session:
        """The open session, for work to capture before its first request."""
        with self._state_lock:
            return self._api, self._api_guard

    def _report_refused(self, session: Session, exc: Exception) -> bool:
        """End ``session`` because iCloud refused a request made under it; whether it did.

        Every session-ending report goes through here. It ends the session only while that
        session is still the open one and no newer sign-in has started: a newer sign-in has
        its own state to report, and the check and the report take turns with it under
        _session_lock. When this returns False for a refusal, the work that made the request
        holds or runs again under the newer session; it must not report an error of its own.
        If the refused session is still open while a newer sign-in is under way, it stops
        being usable now, so waiting work holds until that sign-in reports.
        """
        if not _is_refusal(exc):
            return False
        # A discovery inside the work names the session it ran under, which may be newer.
        api, guard = getattr(exc, "chitra_session", session)
        with self._session_lock:
            with self._state_lock:
                still_open = self._api is api and self._api_guard is guard and not self._retired
                current = still_open and self._session_guard is guard
            if current:
                if isinstance(exc, PyiCloudPCSTimeoutException):
                    self._emit_adp_blocked()
                else:
                    self._emit_session_expired()
            elif still_open and self._auth_ready.is_set():
                self._auth_ready.clear()
                self._emit_capabilities()
        return current

    def _do_clear_library(self) -> SyncServer | None:
        """The user chose to replace the other account's library with the new one's."""
        with self._state_lock:
            api, self._mismatched_api = self._mismatched_api, None
            if api is None:
                return None
            # Keep the new session; everything else this instance runs may be the old account's.
            guard, self._session_guard = self._session_guard, None
        self._retire()
        successor = self._successor()
        successor._apple_id = self._apple_id
        successor._session_guard = guard
        successor._clearing = True
        threading.Thread(target=successor._clear_library, args=(api,), daemon=True, name="chitra-clear").start()
        return successor

    def _clear_library(self, api: Any) -> None:
        self._emit_auth_state({"event": "auth_state", "state": "clearing_library", "apple_id": self._apple_id, "hint": ""})
        try:
            self.db.clear_icloud_library()
            self._delete_cached_files()
            self.db.scrub()
            self._emit({"event": "library_cleared"})
            self._open_session(api, self._session_guard, replace_library=True)
            self._clearing = False
        except Exception as exc:
            if self._stop_event.is_set():
                return  # signed out or quitting: the library keeps its owner, so this is asked again
            with self._state_lock:
                self._mismatched_api = api
                self._clearing = False
            self._emit({"event": "error", "code": "clear_library", "message": redact_text(f"Could not clear the library: {exc}")})
            self._emit_auth_state({"event": "auth_state", "state": "account_mismatch", "apple_id": self._apple_id, "hint": ""})

    def _delete_cached_files(self) -> None:
        """Delete every cached photo and video that the catalog no longer lists, and the image index."""
        # Made from those photos by share/index/chitra_index.py. A build still running loses the
        # file it writes to, and the next one reads the catalog afresh.
        for suffix in ("", "-wal", "-shm"):
            self.db.db_path.with_name(f"index.db{suffix}").unlink(missing_ok=True)
        self.db.drop_unused_cache_entries()  # again: the UI may have been saving a preview
        keep = self.db.cached_rel_paths()
        # A tier's files are spread evenly over its folders, so folders done is the progress.
        # clipboard and drag hold copies the UI staged for other apps. Previews go last: the
        # UI takes back one it saves after the file it was made from is gone (ensurePreview).
        tiers = sorted(CACHE_TIER_DIRS.values(), key=lambda name: name == CACHE_TIER_DIRS["preview"])
        folders = [entry for name in ("clipboard", "drag", *tiers)
                   if (self.cache_dir / name).is_dir() for entry in (self.cache_dir / name).iterdir()]
        percent = -1
        for done, entry in enumerate(folders):
            if done * 100 // len(folders) != percent:
                percent = done * 100 // len(folders)
                self._emit({"event": "library_removal", "percent": percent})
            self._delete_tree(entry, keep)
        # And what the UI saved since the folders were listed.
        self._delete_tree(self.cache_dir / CACHE_TIER_DIRS["preview"], keep)
        self.db.drop_unused_cache_entries()

    def _delete_tree(self, entry: Path, keep: set[str]) -> None:
        """Delete ``entry`` and everything in it, except the cached files named in ``keep``."""
        def unreadable(exc: OSError) -> None:
            raise exc  # os.walk would skip the folder, and its photos would stay

        files = [entry]
        if entry.is_dir() and not entry.is_symlink():
            files = (Path(folder, name) for folder, _dirs, names in os.walk(entry, onerror=unreadable) for name in names)
        for path in files:
            if self._stop_event.is_set():
                raise RuntimeError("interrupted")
            if path.relative_to(self.cache_dir).as_posix() not in keep:
                path.unlink(missing_ok=True)
        if entry.is_dir() and not entry.is_symlink():
            for folder, _dirs, _names in os.walk(entry, topdown=False):
                with contextlib.suppress(OSError):  # still holds a kept file
                    os.rmdir(folder)

    @property
    def _removal_marker(self) -> Path:
        """Exists from the user's choice to remove the library until all of it is gone."""
        return self.db.db_path.with_name("library-removal")

    def _start_removing_library(self, session_left: Exception | None) -> None:
        self._clearing = True
        threading.Thread(target=self._remove_library, args=(session_left,), daemon=True, name="chitra-remove").start()

    def _remove_library(self, session_left: Exception | None) -> None:
        """Signed out, and the user chose to keep nothing here. iCloud is never touched."""
        self._emit_auth_state({"event": "auth_state", "state": "clearing_library", "apple_id": "", "hint": ""})
        try:
            self.db.clear_icloud_library()
            self._emit({"event": "library_cleared"})
            self._delete_cached_files()
            # Images pasted to be uploaded, which is cancelled.
            with contextlib.suppress(FileNotFoundError):
                shutil.rmtree(self.db.db_path.with_name("pasted"))
            self.db.forget_library()
            self.db.scrub()
            if session_left is not None:
                raise session_left
            self._removal_marker.unlink(missing_ok=True)
        except Exception as exc:
            if self._stop_event.is_set():
                return  # quitting: the next start carries on
            self._removal_failed(exc)
            return
        self._removal_ended()

    def _removal_failed(self, exc: Exception) -> None:
        # The reason's text in the UI says that the next start tries again.
        self._emit({"event": "error", "code": "clear_library", "reason": "remove_library",
                    "message": redact_text(f"Could not remove the library: {exc}")})
        self._removal_ended()

    def _removal_ended(self) -> None:
        self._clearing = False
        self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": "", "hint": ""})

    def _delete_session(self) -> Exception | None:
        """Delete the session cookies and the Apple ID. Returns why, if any of it stayed.

        Only from the command loop: no sign-in made since can lose its session to this.
        """
        failed: Exception | None = None
        try:
            children = list(self.session_dir.iterdir())
        except FileNotFoundError:
            children = []
        except OSError as exc:
            children, failed = [], exc
        for child in children:
            try:
                if child.is_dir() and not child.is_symlink():
                    shutil.rmtree(child)
                else:
                    child.unlink(missing_ok=True)
            except OSError as exc:
                failed = exc
        try:
            self._clear_apple_id()
        except Exception as exc:
            failed = exc
        if isinstance(failed, OSError):  # without the path: the files are named after the Apple ID
            failed = OSError(failed.errno, failed.strerror)
        return failed

    def _do_sign_out(self, *, remove_library: bool = False) -> SyncServer:
        # First of all, before waiting for anything: a removal cut short from here on is
        # finished later. Again once retired, as a sign-in ending just then deletes the file.
        # Keeping the library also calls off an earlier removal that failed.
        unmarked: OSError | None = None
        for step in (lambda: None, self._retire):
            step()
            try:
                if remove_library:
                    self._removal_marker.touch(mode=0o600)
                else:
                    self._removal_marker.unlink(missing_ok=True)
                unmarked = None
            except OSError as exc:
                unmarked = exc
        session_left = self._delete_session()

        successor = self._successor()
        if remove_library and unmarked is None:
            successor._start_removing_library(session_left)
            return successor
        if unmarked is not None:  # don't start a removal that, cut short, would never be finished
            what = ("Could not remove the library" if remove_library
                    else "The library may still be removed at the next start, which could not be called off")
            successor._emit({"event": "error", "code": "clear_library", "message": redact_text(f"{what}: {unmarked}")})
        if session_left is not None:  # last, because the UI shows the last error
            successor._emit({"event": "error", "code": "auth", "message": redact_text(
                f"Could not delete the saved sign-in, so Chitra may sign in again: {session_left}")})
        successor._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": "", "hint": ""})
        return successor

    def _do_auth_resume(self, apple_id: str) -> None:
        state, hint, hint_code = "session_expired", "", ""
        guard: SessionGuard | None = None
        try:
            resolved = apple_id or (self._load_apple_id() or "")
            if not resolved:
                self._auth_ready.clear()
                self._emit_auth_state({"event": "auth_state", "state": "needs_login", "hint": ""})
                return

            self._apple_id = resolved
            candidate = self._factory(
                resolved,
                password=None,
                cookie_directory=str(self.session_dir),
                authenticate=False,
            )
            guard = self._claim_session(candidate)
            if guard is None:
                return
            if reuse_cached_session(candidate):
                if self._session_guard is not guard:
                    return
                _configure_session_pool(candidate)
                try:  # an older version kept it in the keyring only
                    guard.persist(lambda: self._save_apple_id(resolved))
                except OSError as exc:
                    self._log(f"Could not save Apple ID: {exc}")
                self._log(f"Resumed cached iCloud session for {resolved}")
                self._open_session(candidate, guard)
                return
        except PyiCloudPCSTimeoutException as exc:
            state = "adp_blocked"
            hint = redact_text(f"Advanced Data Protection web access timed out: {exc}")
            hint_code = "adp_blocked"
        except PyiCloudConnectionException as exc:
            state = "offline"
            self._log(f"Offline during auth_resume: {exc}")
        except Exception as exc:
            self._log(f"Cached session check failed: {exc}")

        if guard is not None and self._session_guard is not guard:
            return  # a newer sign-in took over while this one waited for the network
        self._auth_ready.clear()
        payload: dict[str, Any] = {"event": "auth_state", "state": state, "apple_id": self._apple_id, "hint": hint}
        if hint_code:
            payload["hint_code"] = hint_code
        self._emit_auth_state(payload)

    def _do_auth_login(self, apple_id: str, password: str) -> None:
        if not apple_id or not password:
            self._auth_ready.clear()
            self._emit_auth_state({"event": "auth_state", "state": "needs_login",
                                   "hint": "Apple ID and password required.",
                                   "hint_code": "credentials_required"})
            return
        self._apple_id = apple_id
        self._auth_ready.clear()
        try:
            api = self._factory(
                apple_id,
                password=password,
                cookie_directory=str(self.session_dir),
                authenticate=False,
            )
            guard = self._claim_session(api)
            if guard is None:
                return
            authenticate_with_password(api)
        except PyiCloudPCSTimeoutException:
            self._emit_auth_state({
                "event": "auth_state",
                "state": "adp_blocked",
                "apple_id": apple_id,
                "hint": "Enable Settings → [Your Name] → iCloud → Access iCloud Data on the Web, then retry.",
                "hint_code": "adp_web_access",
            })
            return
        except PyiCloudAccountLockedException:
            self._emit({"event": "error", "code": "auth", "reason": "account_locked",
                        "message": "This Apple Account is locked. Unlock it at iforgot.apple.com, then try again."})
            self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return
        except (PyiCloudSecurityKeyException, PyiCloudSecurityKeyTimeoutException):
            self._emit({"event": "error", "code": "auth", "reason": "security_keys_unsupported",
                        "message": "Hardware security keys are not yet supported for iCloud sign-in."})
            self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return
        except PyiCloudServiceNotActivatedException:
            self._emit({"event": "error", "code": "auth", "reason": "photos_not_enabled",
                        "message": "iCloud Photos is not enabled on this Apple Account."})
            self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return
        except PyiCloudConnectionException:
            self._emit({"event": "error", "code": "auth", "reason": "icloud_unreachable",
                        "message": "Could not reach Apple's iCloud servers. Check your internet connection and retry."})
            self._emit_auth_state({"event": "auth_state", "state": "offline", "apple_id": apple_id, "hint": ""})
            return
        except PyiCloudFailedLoginException:
            self._emit({"event": "error", "code": "auth", "reason": "invalid_credentials",
                        "message": "Incorrect Apple Account email or password."})
            self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return
        except Exception as exc:
            self._emit({"event": "error", "code": "auth", "message": redact_text(f"iCloud sign-in failed: {exc}")})
            self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return

        _configure_session_pool(api)
        try:
            guard.persist(lambda: self._save_apple_id(apple_id))
        except Exception as exc:
            self._log(f"Could not save Apple ID: {exc}")

        if getattr(api, "requires_2sa", False) and not getattr(api, "requires_2fa", False):
            self._emit({"event": "error", "code": "auth", "reason": "legacy_2sa_unsupported",
                        "message": "Legacy two-step verification (2SA) is not supported. Upgrade your Apple Account to two-factor authentication (2FA)."})
            self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return

        if getattr(api, "requires_2fa", False):
            with self._session_lock:  # a newer sign-in claims before this, clearing it, or after
                with self._state_lock:
                    if self._session_guard is not guard or self._retired:
                        return
                    self._api = None
                    self._unverified_api = api
                self._emit_auth_state({
                    "event": "auth_state",
                    "state": "needs_2fa",
                    "apple_id": apple_id,
                    "hint": "Enter the 6-digit code sent to your trusted Apple device.",
                    "hint_code": "enter_2fa_code",
                })
            return

        self._open_session(api, guard)

    def _do_auth_2fa(self, code: str) -> None:
        with self._state_lock:
            api, guard = self._unverified_api, self._session_guard
        if api is None:
            self._auth_ready.clear()
            self._emit_auth_state({"event": "auth_state", "state": "needs_login",
                                   "hint": "Sign in first.", "hint_code": "sign_in_first"})
            return
        try:
            ok = bool(api.validate_2fa_code(code))
            if not ok:
                self._emit({"event": "error", "code": "auth", "reason": "invalid_2fa_code",
                            "message": "Invalid 2FA verification code."})
                self._emit_auth_state({"event": "auth_state", "state": "needs_2fa", "apple_id": self._apple_id, "hint": ""})
                return
            if not getattr(api, "is_trusted_session", False):
                api.trust_session()
        except PyiCloudConnectionException:
            self._emit({"event": "error", "code": "auth", "reason": "icloud_unreachable",
                        "message": "Could not reach Apple's iCloud servers. Check your internet connection and retry."})
            self._emit_auth_state({"event": "auth_state", "state": "needs_2fa", "apple_id": self._apple_id, "hint": ""})
            return
        except (
            PyiCloudTrustedDeviceVerificationException,
            PyiCloudTrustedDevicePromptException,
            PyiCloud2FARequiredException,
            PyiCloudAPIResponseException,
            PyiCloudFailedLoginException,
            PyiCloudException,
        ) as exc:
            self._emit({"event": "error", "code": "auth", "message": redact_text(f"2FA failed: {exc}")})
            self._emit_auth_state({"event": "auth_state", "state": "needs_2fa", "apple_id": self._apple_id, "hint": ""})
            return
        except Exception as exc:
            self._emit({"event": "error", "code": "auth", "message": redact_text(f"2FA error: {exc}")})
            self._emit_auth_state({"event": "auth_state", "state": "needs_2fa", "apple_id": self._apple_id, "hint": ""})
            return

        self._open_session(api, guard)

    def _start_sync(self, *, mode: str) -> None:
        with self._state_lock:
            if self._api is None:
                return
            if self._sync_running:
                if self._sync_cancel.is_set() or self._sync_backfilling:
                    full = "full" in (mode, self._sync_next_mode)
                    self._sync_next_mode = "full" if full else mode
                return
            self._sync_running = True
            self._sync_cancel.clear()
            self._sync_thread = threading.Thread(target=self._sync_loop, args=(mode,), daemon=True)
            self._sync_thread.start()

    def _sync_after_upload(self) -> None:
        """An uploaded photo couldn't be read back: fetch it with an incremental pass, after
        the one running if any, unless the user paused library updates."""
        with self._state_lock:
            if self._sync_paused or self._api is None:
                return
            if self._sync_running and not self._sync_cancel.is_set():
                self._sync_next_mode = self._sync_next_mode or "incremental"
                return
        self._start_sync(mode="incremental")

    def _stop_sync(self) -> None:
        with self._state_lock:
            self._sync_next_mode = None
            if self._sync_running:
                self._sync_cancel.set()

    def _sync_stopping(self) -> bool:
        """True when the running sync should stop at its next checkpoint (pause or shutdown)."""
        return self._stop_event.is_set() or self._sync_cancel.is_set()

    def _sync_lost_session(self, exc: Exception) -> bool:
        """Whether a failure of this sync is its session's: iCloud refused it, or a newer
        sign-in replaced the session. The one place a sync decides that; callers report
        nothing when it says so.

        Either way the sync stops at its next checkpoint, so a refused session is asked
        nothing more (the album pass after the photo zones, say). A refusal ends the session
        if it is still current. Under a session a newer sign-in has replaced, it ends nothing,
        and no failure (offline, say) is an error of the new session: _sync_loop runs the
        sync again under that one.
        """
        refused = _is_refusal(exc)
        session = getattr(exc, "chitra_session", self._sync_session)  # a discovery's own session
        if refused:
            self._report_refused(session, exc)
        else:
            with self._state_lock:
                if not self._replaced_locked(session):
                    return False
        self._sync_cancel.set()
        return True

    def _replaced_locked(self, session: Session) -> bool:
        """Whether a sign-in has opened a newer session than ``session``; hold _state_lock."""
        api, guard = session
        return self._api is not None and (self._api is not api or self._api_guard is not guard)

    def _sync_loop(self, mode: str) -> None:
        try:
            while True:
                self._run_sync(mode)
                with self._state_lock:
                    # Decide and clear _sync_running under one lock, or a sync_start in
                    # between would queue a run nobody picks up.
                    next_mode, self._sync_next_mode = self._sync_next_mode, None
                    self._sync_backfilling = False
                    # A sign-in since sent a sync_start that found this run going and was
                    # dropped: run again under its session, in full if a full run was cut short.
                    if self._replaced_locked(self._sync_session) and not self._sync_paused:
                        rerun = mode if self._sync_cancel.is_set() else "incremental"
                        next_mode = "full" if "full" in (rerun, next_mode) else rerun
                    # A run queued while the session is refused waits for the sign-in's sync.
                    if next_mode is None or self._stop_event.is_set() or not self._auth_ready.is_set():
                        # Not before: with a run to follow, that one's first phase ends it.
                        self._end_background()
                        self._sync_running = False
                        return
                    self._sync_cancel.clear()
                mode = next_mode
        except BaseException:
            with self._state_lock:
                self._end_background()
                self._sync_running = False
                self._sync_backfilling = False
                # Not run now: what failed (the disk, say) would likely fail it too. The next
                # focus or R syncs, and must not find this request still queued.
                self._sync_next_mode = None
            if not self._retired:  # signed out: the catalog closed under it
                raise

    def _ensure_libraries(self, *, force_refresh: bool = False) -> dict[str, Any]:
        return self._session_libraries(force_refresh=force_refresh)[0]

    def _session_libraries(self, *, force_refresh: bool = False) -> tuple[dict[str, Any], Any | None, Session]:
        """The CloudKit libraries, the shared stream's library, and the session they belong to,
        which may be newer than one captured before: requests through them are its requests."""
        with self._lib_lock:
            if not force_refresh:
                with self._state_lock:
                    if self._libraries:
                        return dict(self._libraries), self._shared_stream_lib, (self._api, self._api_guard)
            while True:
                opened = self._discover_for_current_session()
                if opened is not None:
                    return opened

    def _discover_for_current_session(self) -> tuple[dict[str, Any], Any | None, Session] | None:
        """Discover and publish the current session's libraries (as _session_libraries returns
        them); None if a sign-in replaced it meanwhile, so the caller discovers again for it."""
        with self._state_lock:
            api, guard = self._api, self._api_guard
            previous = dict(self._libraries)
        if api is None:
            return {}, None, (None, None)
        before = self.capabilities()
        try:  # every request discovery makes
            photos = api.photos
            libs = _discover_libraries(photos, previous)
            shared_stream = getattr(photos, "_shared_library", None)
            if shared_stream is None:
                for candidate in libs.values():
                    if type(candidate).__name__ == "PhotoStreamLibrary":
                        shared_stream = candidate
                        break
            cloudkit_libs = {k: v for k, v in libs.items() if type(v).__name__ != "PhotoStreamLibrary"}
        except Exception as exc:
            with self._state_lock:
                replaced = self._api is not api
                if not replaced:  # under the lock: never after a newer session's "authenticated"
                    self._emit({"event": "libraries_failed"})
            if replaced:  # an old session's failure: discover again, for the session now open
                return None
            exc.chitra_session = (api, guard)  # type: ignore[attr-defined]  # whose failure it is
            raise
        with self._state_lock:
            if self._api is not api:  # signed in again meanwhile: these are the old session's
                return None
            self._libraries = cloudkit_libs
            self._shared_stream_lib = shared_stream
        caps = self.capabilities()
        if caps != before:  # the libraries decide canAlbums
            self._emit_capabilities()
        if self._icloud_writes and self._auth_ready.is_set() and not caps["canAlbums"]:
            self._emit({"event": "libraries_failed"})  # e.g. only the shared ones opened
        return dict(cloudkit_libs), shared_stream, (api, guard)

    def _get_shared_stream_library(self) -> Any | None:
        with self._state_lock:
            if self._shared_stream_lib is not None:
                return self._shared_stream_lib
        self._ensure_libraries()
        with self._state_lock:
            return self._shared_stream_lib

    def _find_library_for_zone(self, zone_name: str) -> Any | None:
        libs = self._ensure_libraries()
        for lib in libs.values():
            zid = getattr(lib, "zone_id", None)
            zname = str(zid["zoneName"]) if isinstance(zid, dict) and "zoneName" in zid else ""
            if zname == zone_name:
                return lib
        return None

    def _batch_lookup_assets(
        self,
        lib: Any,
        zone_name: str,
        items: list[tuple[str, str | None]],
        *,
        pin: bool = False,
        cache: bool = True,
        strict: bool = False,
    ) -> dict[str, Any]:
        """O(1) batched CloudKit records/lookup replacing slow lib.all._get_photo() scans.

        For each ``(asset_id, master_id)`` pair:
        - When ``master_id`` is known, look up ``[asset_id, master_id]`` together in chunks of
          25 assets (50 recordNames per RPC).
        - When ``master_id`` is unknown, batch-lookup ``[asset_id]`` first, extract
          ``fields.get_value("masterRef").recordName``, then batch-lookup the ``CPLMaster``
          records in chunks of 25 assets.

        A failed lookup is logged and its assets are missing from the result, except an
        auth error, which is raised. With ``strict`` every failure is raised: the caller
        needs to tell "not in iCloud any more" from "could not ask".
        """
        if not items:
            return {}

        all_album = _all_photos(lib)
        client = getattr(all_album, "_client", None)
        process_fn = getattr(all_album, "_process_photo_list_response", None)
        if client is None or not hasattr(client, "lookup") or not callable(process_fn):
            return {}

        zone_id_req = _make_zone_id_req(getattr(lib, "zone_id", None), fallback_zone_name=zone_name)

        known_pairs: list[tuple[str, str]] = []
        unknown_ids: list[str] = []
        seen_ids: set[str] = set()
        for aid, mid in items:
            if not aid or aid in seen_ids:
                continue
            seen_ids.add(aid)
            if mid:
                known_pairs.append((aid, mid))
            else:
                unknown_ids.append(aid)

        found: dict[str, Any] = {}

        def _lookup(names: list[str]) -> list[Any]:
            resp = client.lookup(record_names=names, zone_id=zone_id_req)
            records = list(getattr(resp, "records", None) or [])
            if strict:
                # CloudKit can throttle single records inside a successful response.
                for rec in records:
                    code = getattr(rec, "serverErrorCode", None)
                    if code in RETRYABLE_RECORD_ERRORS:
                        raise PhotosRateLimited(f"records/lookup: {code}")
            return records

        def _store_processed(records: list[Any]) -> None:
            for asset in process_fn(records):
                aid = str(getattr(asset, "asset_id", None) or getattr(asset, "id", ""))
                if not aid:
                    continue
                if cache or pin:
                    self._cache_live_asset(aid, zone_name, asset, pin=pin)
                found[aid] = asset

        # 1. Known (asset_id, master_id) pairs: 1 RPC per 25 assets (up to 50 recordNames).
        for start in range(0, len(known_pairs), LOOKUP_BATCH_ASSETS):
            if self._stop_event.is_set():
                break
            chunk = known_pairs[start : start + LOOKUP_BATCH_ASSETS]
            rec_names: list[str] = []
            seen_rec: set[str] = set()
            for aid, mid in chunk:
                for rn in (aid, mid):
                    if rn and rn not in seen_rec:
                        seen_rec.add(rn)
                        rec_names.append(rn)
            try:
                records = _lookup(rec_names)
                _store_processed(records)

                # If an asset's masterRef differed from the cached master_id, fetch missing masters.
                extra_masters: list[str] = []
                for rec in records:
                    rtype = getattr(rec, "recordType", None) or (rec.get("recordType") if isinstance(rec, dict) else "")
                    rname = getattr(rec, "recordName", None) or (rec.get("recordName") if isinstance(rec, dict) else "")
                    if rtype == "CPLAsset" and rname and rname not in found:
                        mname = _extract_master_ref_name(rec)
                        if mname and mname not in seen_rec:
                            seen_rec.add(mname)
                            extra_masters.append(mname)
                if extra_masters:
                    _store_processed(records + _lookup(extra_masters))
            except Exception as exc:
                if strict or _is_auth_error(exc):
                    raise
                self._log(f"Batched records/lookup failed in {zone_name}: {exc}")

        # 2. Unknown master_id (e.g. incremental changes/zone): lookup assets, read masterRef, lookup masters.
        for start in range(0, len(unknown_ids), LOOKUP_BATCH_ASSETS):
            if self._stop_event.is_set():
                break
            chunk_ids = unknown_ids[start : start + LOOKUP_BATCH_ASSETS]
            try:
                asset_records = _lookup(chunk_ids)
                master_names: list[str] = []
                seen_m: set[str] = set()
                for rec in asset_records:
                    mname = _extract_master_ref_name(rec)
                    if mname and mname not in seen_m:
                        seen_m.add(mname)
                        master_names.append(mname)
                if not master_names:
                    continue
                _store_processed(asset_records + _lookup(master_names))
            except Exception as exc:
                if strict or _is_auth_error(exc):
                    raise
                self._log(f"Two-step records/lookup failed in {zone_name}: {exc}")

        return found

    def _upsert_asset_batch(self, rows: list[AssetRow], **kwargs: Any) -> tuple[int, int]:
        # Serialize only the short catalog transaction, never a network request.
        with self._favorite_lock:
            for row in rows:
                if row.source_id == "icloud":
                    key = (row.zone_name, row.asset_id)
                    value = self._favorite_overrides.get(key)
                    if value is not None:
                        row.is_favorite = value
                    if key in self._deleted_overrides:
                        row.is_deleted = True
                        row.in_recently_deleted = True  # a delete iCloud just confirmed (#24)
            return self.db.upsert_asset_batch(rows, **kwargs)

    def _start_asset_write(self, msg: dict[str, Any]) -> None:
        """``set_favorite`` or ``delete_asset``, for one photo or many."""
        deletion = msg["cmd"] == "delete_asset"
        reply = {"event": "delete_result" if deletion else "favorite_result", "id": msg.get("id"),
                 "source_id": msg.get("source_id"), **({} if deletion else {"favorite": msg.get("favorite")})}
        ids = msg.get("asset_ids")
        code = ""
        if (msg.get("source_id") != "icloud" or not isinstance(ids, list) or not 0 < len(ids) <= ASSET_WRITE_MAX
                or not all(isinstance(i, str) and i for i in ids)
                or not (deletion or type(msg.get("favorite")) is bool)):
            code = "invalid_request"
        elif not self.capabilities()["canDelete" if deletion else "canFavorite"]:
            code = "writes_unavailable"
        else:
            with self._favorite_lock:
                if self._asset_write_busy or self._stop_event.is_set():
                    code = "write_busy"
                else:
                    self._asset_write_busy = True
                    self._asset_write_thread = threading.Thread(
                        target=self._write_assets, args=(reply, list(dict.fromkeys(ids))), daemon=True,
                        name="chitra-asset-write")
                    self._asset_write_thread.start()
        if code:
            self._emit({**reply, "ok": False, "code": code, "done": [], "failed": []})

    def _write_assets(self, reply: dict[str, Any], ids: list[str]) -> None:
        """Favorite, unfavorite or delete photos, a batch of one library at a time.

        Every photo ends in ``done`` (iCloud confirmed it, and the catalog has it) or in
        ``failed``. As with an album add, the first request that fails as a whole, or whose
        answer leaves a photo out, ends the run: nothing iCloud may have taken is sent again.
        """
        deletion = reply["event"] == "delete_result"
        field, value = ("isDeleted", 1) if deletion else ("isFavorite", int(reply["favorite"]))
        capability = "canDelete" if deletion else "canFavorite"
        what = "Delete" if deletion else "Favorite"
        done: list[str] = []
        failed: dict[str, str] = {}
        refusal: Exception | None = None
        session = self._current_session()  # before any request
        api = session[0]

        def record(zone_name: str, confirmed: list[str]) -> None:
            with self._favorite_lock:
                if self._stop_event.is_set():  # shutting down, or this catalog is someone else's now
                    return
                if deletion:
                    self.db.mark_assets_deleted(confirmed)
                else:
                    self.db.set_assets_favorite(confirmed, bool(value))
                if self._favorite_sync_active:
                    keys = [(zone_name, i) for i in confirmed]
                    if deletion:
                        self._deleted_overrides.update(keys)
                    else:
                        self._favorite_overrides.update(dict.fromkeys(keys, bool(value)))
            done.extend(confirmed)

        try:
            zones: dict[str, list[str]] = {}
            for asset_id in ids:
                if info := self.db.lookup_asset_zone(asset_id, "icloud"):
                    zones.setdefault(info["zone_name"], []).append(asset_id)
                else:
                    failed[asset_id] = "unavailable"
            libraries = {lib.zone_id.get("zoneName"): lib for lib in self._ensure_libraries().values()} if zones else {}
            for zone_name in [z for z in zones if z not in libraries]:
                self._log(f"{what} write: iCloud library unavailable")
                failed.update(dict.fromkeys(zones.pop(zone_name), "unavailable"))
            for zone_name, batch in [(z, wanted[at:at + ASSET_WRITE_BATCH]) for z, wanted in zones.items()
                                     for at in range(0, len(wanted), ASSET_WRITE_BATCH)]:
                refused = update_assets(
                    libraries[zone_name], batch, field, value, on_done=lambda got, z=zone_name: record(z, got),
                    authorize=lambda: self._api is api and self.capabilities()[capability]
                    and not self._stop_event.is_set())
                if refused:
                    self._log(f"{what} write: iCloud didn't take {len(refused)} photos: "
                              f"{', '.join(sorted(set(refused.values())))}")
                codes = {NOT_ACKNOWLEDGED: "not_confirmed", UNAVAILABLE: "unavailable"}
                failed.update({i: codes.get(code, "refused") for i, code in refused.items()})
                if NOT_ACKNOWLEDGED in refused.values():
                    break
        except Exception as exc:
            refusal = exc
            self._log(f"{what} write failed: {exc}")
        finally:
            confirmed = set(done)
            for asset_id in ids:
                if asset_id not in confirmed:
                    failed.setdefault(asset_id, "not_confirmed")
            try:
                if done and not self._stop_event.is_set():
                    self._note_catalog_change(0, 0 if deletion else len(done), len(done) if deletion else 0)
                    self._flush_catalog_batch()
                    if deletion and self.db.held_deletions() != self._held_announced:  # some were among them
                        self._announce_held_deletions(notify=False)
            except Exception as exc:  # iCloud and the catalog have them either way: still answer
                self._log(f"{what} write: could not announce the change: {exc}")
            with self._favorite_lock:
                self._asset_write_busy = False
            self._emit({**reply, "ok": not failed,
                        **({"code": "delete_failed" if deletion else "favorite_failed"} if failed else {}),
                        "done": done, "failed": [{"asset_id": i, "code": c} for i, c in failed.items()]})
            if refusal:
                # After the answer: the UI gives a write up when the session ends, and would
                # call photos failed that iCloud took. A replaced session's: the write just failed.
                self._report_refused(session, refusal)

    def _start_album_create(self, msg: dict[str, Any]) -> None:
        reply = {"event": "album_created", "id": msg.get("id"), "title": msg.get("title")}
        if not album_title_ok(msg.get("title")):
            self._emit({**reply, "ok": False, "code": "invalid_request"})
            return
        if not self.capabilities()["canAlbums"]:
            self._emit({**reply, "ok": False, "code": "writes_unavailable"})
            return
        with self._favorite_lock:
            if self._album_create_busy or self._stop_event.is_set():
                self._emit({**reply, "ok": False, "code": "write_busy"})
                return
            self._album_create_busy = True
        threading.Thread(target=self._write_album_create, args=(reply,), daemon=True,
                         name="chitra-album-create").start()

    def _write_album_create(self, reply: dict[str, Any]) -> None:
        result = {**reply, "ok": False, "code": "album_create_failed"}
        session = self._current_session()  # before any request
        api = session[0]
        try:
            lib = self._uploader._personal_library()
            if lib is None:
                raise ValueError("iCloud library unavailable")
            album_id = create_album(
                lib, reply["title"],
                authorize=lambda: self._api is api and self.capabilities()["canAlbums"]
                and not self._stop_event.is_set(),
                recovered=lambda gaps: self._log("Album create: iCloud's reply lacked or differed in "
                                                 f"{', '.join(gaps)}; found the album stored as sent"))
            if self._retired:  # signed out meanwhile: this catalog is someone else's now
                return
            self.db.add_created_album(album_id, reply["title"])
            self._emit({"event": "albums_updated"})
            result = {**reply, "ok": True, "album_id": album_id}
        except Exception as exc:
            self._report_refused(session, exc)  # never retried: iCloud may have made the album
            self._log(f"Album create failed: {exc}")
        finally:
            with self._favorite_lock:
                self._album_create_busy = False
            self._emit(result)

    def _start_album_add(self, msg: dict[str, Any]) -> None:
        reply = {"event": "album_added", "id": msg.get("id"), "album_id": msg.get("album_id")}
        album_id, ids = msg.get("album_id"), msg.get("asset_ids")
        code = ""
        if (not isinstance(album_id, str) or not album_id or not isinstance(ids, list)
                or not 0 < len(ids) <= ALBUM_ADD_MAX or not all(isinstance(i, str) and i for i in ids)):
            code = "invalid_request"
        elif not self.capabilities()["canAlbums"]:
            code = "writes_unavailable"
        elif not self.db.upload_album(album_id):
            code = "album_unavailable"
        else:
            with self._favorite_lock:
                if self._album_add_busy or self._stop_event.is_set():
                    code = "write_busy"
                else:
                    self._album_add_busy = True
        if code:
            self._emit({**reply, "ok": False, "code": code, "added": [], "failed": []})
            return
        threading.Thread(target=self._write_album_add, args=(reply, list(dict.fromkeys(ids))), daemon=True,
                         name="chitra-album-add").start()

    def _write_album_add(self, reply: dict[str, Any], ids: list[str]) -> None:
        """Put photos of the Personal library in one of its albums, a batch at a time.

        Every photo ends in ``added`` (iCloud confirmed it, and it is in the catalog) or in
        ``failed``. The first request that fails as a whole, or whose answer leaves a photo out,
        ends the run: nothing that iCloud may have taken is sent again, and the rest is left out.
        """
        album_id = reply["album_id"]
        added: list[str] = []
        failed: dict[str, str] = {}
        session = self._current_session()  # before any request
        api = session[0]

        def record(confirmed: list[str]) -> None:
            added.extend(confirmed)
            if not self._retired:  # signed out meanwhile: this catalog is someone else's now
                self.db.add_album_members(album_id, confirmed)

        try:
            mine = self.db.personal_assets(ids)
            failed = {i: "not_addable" for i in ids if i not in mine}
            wanted = [i for i in ids if i in mine]
            lib = self._uploader._personal_library() if wanted else None
            if wanted and lib is None:
                raise ValueError("iCloud library unavailable")
            for start in range(0, len(wanted), ALBUM_ADD_BATCH):
                refused = add_batch_to_album(
                    lib, wanted[start:start + ALBUM_ADD_BATCH], album_id, on_added=record,
                    authorize=lambda: self._api is api and self.capabilities()["canAlbums"]
                    and not self._stop_event.is_set(),
                    on_busy=lambda code: self._log(f"Album add: iCloud was busy ({code}); sending again shortly"))
                if refused:
                    self._log(f"Album add: iCloud didn't take {len(refused)} photos: {', '.join(sorted(set(refused.values())))}")
                failed.update({i: "not_confirmed" if code == NOT_ACKNOWLEDGED else "refused"
                               for i, code in refused.items()})
                if NOT_ACKNOWLEDGED in refused.values():
                    break
        except Exception as exc:
            self._report_refused(session, exc)
            self._log(f"Album add stopped: {exc}")
        finally:
            for asset_id in ids:
                if asset_id not in failed and asset_id not in added:
                    failed[asset_id] = "not_confirmed"
            with self._favorite_lock:
                self._album_add_busy = False
            try:
                if added and not self._retired:
                    self.db.refresh_album_summaries("icloud", [album_id])
                    self._emit({"event": "albums_updated"})
            except Exception as exc:  # the photos are in the album either way: still answer
                self._log(f"Album add: could not refresh the album: {exc}")
            self._emit({**reply, "ok": not failed, **({"code": "album_add_failed"} if failed else {}),
                        "added": added, "failed": [{"asset_id": i, "code": c} for i, c in failed.items()]})

    def _run_sync(self, mode: str) -> None:
        with self._favorite_lock:
            self._favorite_sync_active = True
            self._favorite_overrides.clear()
            self._deleted_overrides.clear()
        try:
            # Before the first request: a sign-in during this sync opens a newer session.
            self._sync_session = self._current_session()
            try:
                # The libraries may be a sign-in's since: this sync's requests are their session's.
                libs, shared_lib, self._sync_session = self._session_libraries(force_refresh=True)
            except Exception as exc:
                # A failed discovery names its session too: the sync failed under that one.
                self._sync_session = getattr(exc, "chitra_session", self._sync_session)
                if not self._sync_lost_session(exc):
                    self._emit({"event": "error", "code": "network", "message": redact_text(f"Sync discovery failed: {_sync_error_text(exc)}")})
                return

            albums_need_sync = mode == "full"
            has_shared_library = False
            primary_zone_lib: tuple[str, Any] | None = None
            crawled_zones: list[tuple[str, Any, ZoneState]] = []

            zones: list[tuple[str, Any, ZoneState | None]] = []
            for lib_key, lib in libs.items():
                if self._sync_stopping():
                    return
                zone_id = getattr(lib, "zone_id", None)
                zone_name = str(zone_id["zoneName"]) if isinstance(zone_id, dict) and "zoneName" in zone_id else str(lib_key)
                is_shared = zone_name.startswith("SharedSync") or getattr(lib, "scope", "") == "shared-library"
                has_shared_library = has_shared_library or is_shared
                if primary_zone_lib is None and not is_shared:
                    primary_zone_lib = (zone_name, lib)
                zones.append((zone_name, lib, self.db.get_zone_state(zone_name)))

            # On first/full/interrupted sync, publish navigation before the first
            # photo request. Reuse the listing unless a zone delta invalidates it.
            members_state = self.db.get_zone_state(USER_ALBUMS_SYNC_SENTINEL)
            initial_sync = mode == "full" or any(
                state is None or not state.initial_crawl_done for _, _, state in zones
            )
            discover_user_first = (
                initial_sync or members_state is None or not members_state.initial_crawl_done
                or self.db.count_active_albums("icloud") == 0
            )
            user_albums = None
            if discover_user_first and primary_zone_lib is not None:
                user_albums = self._discover_user_albums(*primary_zone_lib)
            if self._sync_stopping() or not self._auth_ready.is_set():
                return
            shared_state = self.db.get_zone_state(SHARED_STREAM_SYNC_SENTINEL, source_id="icloud_shared")
            discover_shared_first = initial_sync or shared_state is None or not shared_state.initial_crawl_done
            shared_albums = None
            if discover_shared_first and shared_lib is not None:
                shared_albums = self._discover_shared_albums(shared_lib)
            if self._sync_stopping() or not self._auth_ready.is_set():
                return

            every_zone_read = bool(zones)
            for zone_name, lib, state in zones:
                if self._sync_stopping():
                    return
                if mode != "full" and state and state.initial_crawl_done and state.sync_token:
                    ok, inc_albums_dirty = self._sync_zone_incremental(
                        zone_name, lib, state.sync_token, state.total_remote_count
                    )
                    if ok:
                        every_zone_read = every_zone_read and self._delta_read_to_end
                        if inc_albums_dirty:
                            albums_need_sync = True
                            # Album records can change after early discovery. Do
                            # not complete membership using that older snapshot.
                            # A listing that failed is not sent again before the next sync.
                            if user_albums is not None:
                                discover_user_first = False
                                user_albums = None
                        refreshed = self.db.get_zone_state(zone_name)
                        if refreshed and refreshed.initial_crawl_done:
                            crawled_zones.append((zone_name, lib, refreshed))
                        continue
                    self._log(f"Sync token stale for {zone_name}; falling back to newest-first crawl")

                self.db.upsert_zone_state(
                    USER_ALBUMS_SYNC_SENTINEL, sync_token=None, total_remote_count=0,
                    initial_crawl_done=False,
                )
                self._recently_deleted_stale(zone_name)
                self.db.owe_people(zone_name)  # a crawl doesn't see what changed since the last token
                self._crawl_zone_newest_first(zone_name, lib, mode=mode, existing_state=state)
                refreshed = self.db.get_zone_state(zone_name)
                if refreshed and refreshed.initial_crawl_done:
                    crawled_zones.append((zone_name, lib, refreshed))
                every_zone_read = every_zone_read and bool(refreshed and refreshed.initial_crawl_done)
                albums_need_sync = True

            # Recently Deleted, for each zone that changed since its last complete listing.
            # Before the decision below, so the deletions a listing finds count with the
            # deltas' in one decision. A listing that fails records nothing and doesn't hold
            # the decision up: iCloud's index failing must not stop deletions for good.
            for zone_name, lib, _state in zones:
                if self._sync_stopping():
                    return
                self._sync_recently_deleted(zone_name, lib)
            if self._sync_stopping():
                return

            # Deletions wait until here: only the whole run shows how many there are (F2.14).
            # Before the albums, whose counts and covers leave deleted photos out.
            if every_zone_read:
                self._settle_deletions()

            # Sync user iCloud Albums & folders (PrimarySync) when initial crawl ran,
            # album/container records changed, full sync was requested, no albums exist yet,
            # or a Shared Library account hasn't finished its cross-zone relation backfill.
            if not self._sync_stopping() and primary_zone_lib is not None:
                p_zone, p_lib = primary_zone_lib
                rel_state = self.db.get_zone_state(ALBUM_RELATIONS_ZONE_KEY) if has_shared_library else None
                relations_pending = has_shared_library and (
                    mode == "full" or rel_state is None or not rel_state.initial_crawl_done
                )
                members_state = self.db.get_zone_state(USER_ALBUMS_SYNC_SENTINEL)
                members_pending = members_state is None or not members_state.initial_crawl_done
                if discover_user_first:
                    if user_albums is not None:
                        self._sync_user_albums(
                            p_zone, p_lib, has_shared_library=has_shared_library, mode=mode,
                            discovered=user_albums,
                        )
                elif albums_need_sync or relations_pending or members_pending:
                    self._sync_user_albums(
                        p_zone, p_lib, has_shared_library=has_shared_library, mode=mode
                    )

            if not self._sync_stopping() and shared_lib is not None:
                if not discover_shared_first:
                    self._sync_shared_albums(shared_lib, mode=mode)
                elif shared_albums is not None:
                    self._sync_shared_albums(shared_lib, mode=mode, discovered=shared_albums)

            # Recover any missing album cover thumbnails (user + shared) not yet on disk.
            if not self._sync_stopping():
                self._queue_missing_album_covers()

            # Media types, then details, for zones crawled before they were stored
            # (migrations 008 and 017). Media types first: the sidebar counts them.
            # Last the people (019), for a new library and whenever some changed.
            owe_kinds = [zone for zone in crawled_zones if not zone[2].media_kinds_backfilled]
            owe_details = [zone for zone in crawled_zones if not zone[2].details_backfilled]
            owe_people = [zone for zone in crawled_zones if zone[0] == PERSONAL_ZONE
                          and (self._face_crops_lost(zone[0]) or not zone[2].people_backfilled)]
            if (owe_kinds or owe_details or owe_people) and not self._sync_stopping():
                with self._state_lock:
                    self._sync_backfilling = True
                # The library is up to date: the UI must not show it syncing for this. It hears
                # first what goes on, so that it doesn't show nothing running in between.
                self._flush_catalog_batch()
                passes = [
                    ("media_types", self._backfill_zone_media_kinds, owe_kinds,
                     [(name, state.media_kinds_backfill_rowid) for name, _, state in owe_kinds]),
                    ("details", self._backfill_zone_details, owe_details,
                     [(name, state.details_backfill_rowid) for name, _, state in owe_details]),
                    ("people", self._backfill_people, owe_people, []),
                ]
                idle = False
                for phase, backfill, owed, counted in passes:
                    if not owed:
                        continue
                    self._begin_background(phase, counted)
                    if not idle:
                        self._emit_sync_progress("", 0, 0, "idle", force=True)
                        idle = True
                    for zone in owed:
                        backfill(*zone)
                    self._flush_catalog_batch()  # the details pass sends none and can take hours
        finally:
            with self._favorite_lock:
                self._favorite_sync_active = False
                self._favorite_overrides.clear()
                self._deleted_overrides.clear()
            # The UI reloads on the idle transition; never leave coalesced changes behind it.
            self._flush_catalog_batch()
            self.db.checkpoint()
            self._emit_sync_progress("", 0, 0, "idle", force=True)

    def _settle_deletions(self) -> None:
        """Follow the deletions this sync reported, or hold them and tell the UI (F2.14)."""
        applied, newly_held = self.db.settle_deletions()
        if applied:
            self._note_catalog_change(0, 0, applied)
        if newly_held:
            self._log(f"Mass-delete guard: holding {newly_held} deletions")
        # Photos iCloud reports live again leave the held set on their own.
        if newly_held or self.db.held_deletions() != self._held_announced:
            self._announce_held_deletions(notify=newly_held > 0)

    def _announce_held_deletions(self, *, notify: bool) -> None:
        self._held_announced = count, revision = self.db.held_deletions()
        self._emit({"event": "deletions_held", "count": count, "revision": revision, "notify": notify and count > 0})

    def _apply_deletions(self, revision: Any) -> None:
        """The user chose Apply. Changes only this catalog, so it needs no session."""
        if type(revision) is not int:
            return
        self._applying = True
        self._apply_thread = threading.Thread(target=self._write_apply_deletions, args=(revision,), daemon=True,
                                              name="chitra-apply-deletions")
        self._apply_thread.start()

    def _write_apply_deletions(self, revision: int) -> None:
        try:
            self.db.apply_held_deletions(revision, lambda n: self._note_catalog_change(0, 0, n))
        except Exception as exc:  # the steps before it are committed, the rest stays held
            self._log(f"Could not apply the held deletions: {exc}")
        self._flush_catalog_batch()
        self._emit({"event": "albums_updated"})  # their counts
        if self._retired or self._stop_event.is_set():  # the successor announces what is left
            return
        # Something is left if it failed, or if the set changed since the UI showed it: ask again.
        self._announce_held_deletions(notify=True)
        self._applying = False

    # ------------------------------------------------------------------
    # catalog_batch coalescing
    # ------------------------------------------------------------------
    def _note_catalog_change(self, inserted: int, updated: int = 0, deleted: int = 0) -> None:
        """Record committed catalog changes and emit a coalesced ``catalog_batch``.

        The first change after a quiet period is emitted at once (the UI shows the
        first crawl page immediately); further changes are summed and emitted at most
        every CATALOG_BATCH_MIN_INTERVAL_SEC. Counts in an event are totals since the
        previous event, so consumers that sum them see the same totals as before.
        Called after every crawl page and delta step, with zeros when nothing changed,
        so held-back changes go out within about a second even if no more arrive.
        """
        with self._batch_lock:
            self._batch_pending[0] += max(0, inserted)
            self._batch_pending[1] += max(0, updated)
            self._batch_pending[2] += max(0, deleted)
            if time.monotonic() - self._batch_last_emit_mono < CATALOG_BATCH_MIN_INTERVAL_SEC:
                return
        self._flush_catalog_batch()

    def _flush_catalog_batch(self) -> None:
        with self._batch_lock:
            ins, upd, dels = self._batch_pending
            if ins <= 0 and upd <= 0 and dels <= 0:
                return
            self._batch_pending = [0, 0, 0]
            self._batch_last_emit_mono = time.monotonic()
        self._emit({"event": "catalog_batch", "inserted": ins, "updated": upd, "deleted": dels})

    # ------------------------------------------------------------------
    # changes/zone
    # ------------------------------------------------------------------
    def _sync_zone_incremental(
        self, zone_name: str, lib: Any, sync_token: str, known_total: int
    ) -> tuple[bool, bool]:
        """Apply one changes/zone delta in bounded steps.

        Changes are applied as they stream in, CHANGES_APPLY_CHUNK changed assets
        (looked up, converted, upserted, released) and TOMBSTONE_APPLY_CHUNK
        tombstones at a time, so memory and write-lock hold times don't grow with
        the delta. Whenever every change up to the end of a changes/zone page has
        been applied, that page's sync token is saved, so a delta interrupted after
        hours resumes there instead of starting over.

        Returns ``(ok, albums_dirty)``. ``ok`` is False only when the sync token is
        unusable and the zone must be crawled again. A delta that could not be read or
        applied is reported to the UI, keeps its token and is retried by the next sync.

        Deletions are only recorded, before the token moves past them; _run_sync settles them
        once every zone is read. ``_delta_read_to_end`` says whether this one was.
        """
        self._delta_read_to_end = False
        self._emit_sync_progress(zone_name, 0, known_total, "changes", force=True)
        iter_changes = getattr(lib, "iter_changes", None)
        if not callable(iter_changes):
            return (False, False)

        changed: dict[str, None] = {}  # insertion-ordered set of changed asset ids
        dead_assets: list[str] = []
        dead_masters: list[str] = []
        stats = {"upserted": 0, "deleted": 0, "applied": 0}
        eager: list[tuple[int, str]] = []
        safe_token: str | None = None  # every change up to this token has been read
        records_read = 0
        albums_dirty = False
        album_ids = self.db.get_album_sync_tags("icloud")
        # Albums whose members to read again. Stored with each flush, so before the token
        # moves past the changes that named them. None: every album.
        reread: set[str] | None = set()
        people_changed = False

        def _flush() -> None:
            nonlocal reread, people_changed
            if people_changed:  # stored before the token moves past them; read after the sync
                self.db.owe_people(zone_name)
                people_changed = False
            if reread is None or reread:
                self.db.mark_album_members_pending(reread)
                reread = set()
            if changed or dead_assets or dead_masters:
                self._recently_deleted_stale(zone_name)
            if changed:
                ids = list(changed)
                known = self.db.lookup_assets_zone_batch(ids)
                items = [(rid, (known.get(rid) or {}).get("master_id") or None) for rid in ids]
                resolved = self._batch_lookup_assets(lib, zone_name, items, cache=False, strict=True)
                rows: list[AssetRow] = []
                for rid in ids:
                    asset = resolved.pop(rid, None)
                    if asset is None:
                        continue
                    try:
                        rows.append(_asset_to_row(asset, zone_name))
                    except Exception as exc:
                        self._log(f"Skipping malformed changed record {rid}: {exc}")
                resolved.clear()
                # An album's listing leaves deleted and hidden photos out, so an album read
                # meanwhile lost this one, and no album change comes with its return.
                if self.db.any_photo_not_live(r.asset_id for r in rows if not r.is_deleted and not r.is_hidden):
                    self.db.mark_album_members_pending()
                for start in range(0, len(rows), DB_COMMIT_BATCH_SIZE):
                    u, d = self._upsert_asset_batch(rows[start : start + DB_COMMIT_BATCH_SIZE])
                    self.db.pace_bulk_write()
                    stats["upserted"] += u
                    stats["deleted"] += d
                    self._note_catalog_change(u, 0, d)
                for row in rows:
                    if not row.is_deleted and not row.is_hidden:
                        eager.append((row.capture_epoch_ms, row.asset_id))
                if len(eager) > EAGER_THUMB_PREFETCH:
                    eager.sort(reverse=True)
                    del eager[EAGER_THUMB_PREFETCH:]
                stats["applied"] += len(ids)
                # Only now: a failure above must leave the changes pending.
                changed.clear()
            if dead_assets or dead_masters:
                # After the upserts: a record changed and then deleted in one delta ends deleted.
                self.db.record_deletions(dead_assets, dead_masters)
                # A deletion doesn't say what it was. People go when their own reading gets to
                # it: by then it knows of any crop that moved to someone else before.
                if zone_name == PERSONAL_ZONE and any(self.db.people_named(dead_assets)):
                    self.db.owe_people(zone_name)
                stats["applied"] += len(dead_assets) + len(dead_masters)
                dead_assets.clear()
                dead_masters.clear()
            self._emit_sync_progress(zone_name, stats["applied"], known_total, "changes")

        def _checkpoint(token: str | None) -> None:
            # A shutdown cuts lookups short, so the last flush may not have applied everything.
            if token and token != sync_token and not self._stop_event.is_set():
                self.db.save_sync_token(zone_name, token)

        try:
            # pyicloud 2026.11.2: iter_changes(*, since=...) is keyword-only and yields
            # PhotoChangeEvent; it sets lib.current_sync_token to a page's token just
            # before yielding that page's records.
            # Before the first record the attribute may hold a token from an unrelated
            # query, so only a token seen during this iteration can become safe.
            page_token: str | None = None
            for change in iter_changes(since=sync_token):
                if self._sync_stopping():
                    return (True, albums_dirty)
                tok = getattr(lib, "current_sync_token", None)
                if tok != page_token:
                    # A new page started: every record of page_token's page has been read.
                    if page_token is not None:
                        safe_token = page_token
                    page_token = tok
                records_read += 1
                rec_name = str(getattr(change, "record_name", "") or "")
                rec_type = str(getattr(change, "record_type", "") or "")
                if not rec_name:
                    continue
                deleted = bool(getattr(change, "deleted", False))
                # A deletion carries no record type: recognise album records by their name.
                if rec_type in ("CPLAlbum", "CPLContainerRelation") or (
                    deleted and not rec_type and (rec_name in album_ids or _parse_relation_record_name(rec_name))
                ):
                    if not albums_dirty:
                        self.db.upsert_zone_state(
                            USER_ALBUMS_SYNC_SENTINEL, sync_token=None, total_remote_count=0,
                            initial_crawl_done=False,
                        )
                        self._recently_deleted_stale(zone_name)  # any change in the zone
                    albums_dirty = True
                    # A photo joining or leaving an album changes only their relation, not the
                    # album's record or its change tag. The relation's name has the album's id.
                    relation = _parse_relation_record_name(rec_name)
                    if rec_type == "CPLContainerRelation" and relation is None:
                        reread = None
                    elif reread is not None:
                        reread.add(relation[1] if relation else rec_name)
                    continue
                if deleted:
                    if rec_type == "CPLMaster":
                        dead_masters.append(rec_name)
                    else:
                        dead_assets.append(rec_name)
                elif rec_type in ("CPLAsset", ""):
                    changed[rec_name] = None
                elif rec_type in PEOPLE_RECORD_TYPES:
                    people_changed = True
                if len(changed) >= CHANGES_APPLY_CHUNK or len(dead_assets) + len(dead_masters) >= TOMBSTONE_APPLY_CHUNK:
                    # Flushes always run before the current record joins a new page,
                    # but the records collected so far may span the page boundary, so
                    # only safe_token (the previous page) can be checkpointed.
                    _flush()
                    _checkpoint(safe_token)
            _flush()
            if self._stop_event.is_set():
                return (True, albums_dirty)
        except Exception as exc:
            refused: Exception | None = exc if _is_refusal(exc) else None
            if refused is None:
                self._log(f"Incremental sync failed for {zone_name} after {records_read} change(s): {exc}")
            if records_read:
                # The token was good. Keep what was read, checkpoint the last page read in
                # full, and let the next sync continue from there.
                try:
                    _flush()
                    _checkpoint(safe_token)
                except Exception as flush_exc:
                    if _is_refusal(flush_exc):
                        refused = refused or flush_exc
                    else:
                        self._log(f"Could not apply partial delta for {zone_name}: {flush_exc}")
            self._flush_catalog_batch()
            if self._sync_lost_session(refused or exc):
                return (True, albums_dirty)
            # Failing before the first record may mean a stale token: fall back to the
            # newest-first crawl. It adds to the rows already here and
            # removes none, so what was deleted since that token stays visible.
            if not records_read and not _is_transient_error(exc):
                return (False, albums_dirty)
            self._emit({"event": "error", "code": "network", "message": redact_text(f"Sync error: {_sync_error_text(exc)}")})
            return (True, albums_dirty)

        latest_token = getattr(lib, "current_sync_token", None) or sync_token
        self.db.upsert_zone_state(
            zone_name,
            sync_token=str(latest_token),
            total_remote_count=self.db.count_zone_assets(zone_name),
            initial_crawl_done=True,
        )
        self._delta_read_to_end = True
        self._flush_catalog_batch()

        if eager:
            eager.sort(reverse=True)
            self._queue_fetches(
                tier="thumb",
                asset_ids=[aid for _, aid in eager],
                priority=PRIO_EAGER_NEWEST,
                order_ms={aid: ms for ms, aid in eager},
            )
        return (True, albums_dirty)

    # ------------------------------------------------------------------
    # Recently Deleted (#24)
    # ------------------------------------------------------------------
    def _recently_deleted_stale(self, zone_name: str) -> None:
        """The zone changed: its Recently Deleted is listed again by this or a later sync."""
        key = zone_name + RECENTLY_DELETED_SENTINEL_SUFFIX
        state = self.db.get_zone_state(key)
        if state is None or state.initial_crawl_done:
            self.db.upsert_zone_state(key, sync_token=None, total_remote_count=0, initial_crawl_done=False)

    def _sync_recently_deleted(self, zone_name: str, lib: Any) -> None:
        """List the zone's Recently Deleted and make the catalog agree, if the zone changed.

        The crawl reads an index without deleted photos, and a delta only reports what
        changed since its token, so photos deleted before the first crawl, or during a
        stale token, reach the catalog only through this listing. It also settles which
        deleted rows iCloud still holds: the rest leave the view (never the catalog).

        All or nothing: the listing is read to its end (an empty page) before anything is
        written. A failed, refused, interrupted or odd listing (a record that isn't
        deleted, or can't be parsed) changes nothing and is read again by the next sync.
        """
        key = zone_name + RECENTLY_DELETED_SENTINEL_SUFFIX
        state = self.db.get_zone_state(key)
        if state is not None and state.initial_crawl_done:
            return
        # An unfinished crawl resumes from the oldest row it stored (zone_crawl_frontier_ms):
        # until it is done, every row of the zone must be the crawl's.
        crawl = self.db.get_zone_state(zone_name)
        if crawl is None or not crawl.initial_crawl_done:
            return
        album = _recently_deleted(lib)
        get_at = getattr(album, "_get_photos_at", None)
        if not callable(get_at):
            return
        rows: dict[str, AssetRow] = {}
        token = getattr(lib, "current_sync_token", None)
        try:
            offset = 0
            while True:
                if self._sync_stopping():
                    return
                page = 0
                known = len(rows)
                for asset in get_at(offset, DirectionEnum.ASCENDING, CRAWL_PAGE_SIZE):
                    page += 1
                    row = _asset_to_row(asset, zone_name)
                    if not row.asset_id or not row.is_deleted:
                        raise ValueError("a listed record is not a deleted asset")
                    rows[row.asset_id] = row
                if not page:
                    break
                if len(rows) == known:  # the index ignored the rank: this would never end
                    raise ValueError("a page repeated records already listed")
                offset += page
            # An index can be behind its records: a photo restored a moment ago may still be
            # listed. Before a listed photo that is live here is reported deleted, its record
            # is read by name, as a delta reads it, and that record decides. Usually none is.
            live = self.db.live_assets_without_recorded_deletion(rows)
            if live:
                fresh = self._batch_lookup_assets(lib, zone_name, list(live.items()), cache=False, strict=True)
                for asset_id in live:
                    if asset_id not in fresh:
                        raise ValueError("a listed photo's record could not be read")
                    row = _asset_to_row(fresh[asset_id], zone_name)
                    if row.is_deleted:
                        rows[asset_id] = row
                    else:
                        del rows[asset_id]  # live in iCloud: the index has yet to catch up
        except Exception as exc:
            if not self._sync_lost_session(exc):
                self._log(f"Recently Deleted listing failed for {zone_name}; nothing changed: {exc}")
            return
        finally:
            # A query moves the library's token; the zone's saved position is the delta's.
            try:
                lib.current_sync_token = token
            except Exception:
                pass
        if self._sync_stopping():  # paused during the last request: an interrupted listing
            return
        with self._favorite_lock:
            keep = [aid for zone, aid in self._deleted_overrides if zone == zone_name]
            changed = self.db.apply_recently_deleted_listing(zone_name, rows.values(), keep=keep)
        self.db.upsert_zone_state(key, sync_token=None, total_remote_count=len(rows), initial_crawl_done=True)
        self._note_catalog_change(0, changed, 0)

    # ------------------------------------------------------------------
    # Initial newest-first crawl
    # ------------------------------------------------------------------
    def _crawl_zone_newest_first(
        self,
        zone_name: str,
        lib: Any,
        *,
        mode: str = "incremental",
        existing_state: ZoneState | None = None,
    ) -> None:
        """Crawl a zone newest first in CRAWL_PAGE_SIZE pages, resumable at any point.

        Rows and ``crawl_offset`` commit together, so a crash loses at most the
        uncommitted pages, which the next run fetches again. Offsets are only an
        estimate of where to continue: remote deletions move later assets to lower
        ranks. Every page after the first therefore starts CRAWL_OVERLAP ranks early
        and must reach back to the crawl frontier (the capture time of the oldest
        asset stored); a page that starts below it proves assets moved up, and the
        crawl rewinds (doubling) until it overlaps again. Additions only cause
        harmless re-fetches. The crawl ends on an empty page or a short final page,
        never on the stale count from when it started.
        """
        # Preserve the initial pre-crawl sync_token while initial_crawl_done == 0
        # (only capture a fresh token when missing or mode == "full").
        existing_zone_count = self.db.count_zone_assets(zone_name)
        not_done = existing_state is None or not existing_state.initial_crawl_done
        stored_offset = existing_state.crawl_offset if existing_state is not None else 0

        is_resuming = False
        resume_base_offset = 0
        frontier: int | None = None
        if mode != "full" and not_done and (stored_offset > 0 or existing_zone_count > CRAWL_PAGE_SIZE):
            is_resuming = True
            resume_base_offset = max(stored_offset, existing_zone_count)
            frontier = self.db.zone_crawl_frontier_ms(zone_name)

        preserve_token = (
            mode != "full"
            and existing_state is not None
            and not existing_state.initial_crawl_done
            and bool(existing_state.sync_token)
        )
        if preserve_token and existing_state is not None:
            initial_token = existing_state.sync_token
        else:
            initial_token = getattr(lib, "current_sync_token", None)
            # What changed in the albums before this token is unknown. A resumed crawl keeps its
            # token, so the deltas after it name every album changed since one was read.
            self.db.mark_album_members_pending()

        all_album = _all_photos(lib)
        try:
            total = len(all_album)
        except Exception:
            total = 0

        self.db.upsert_zone_state(
            zone_name,
            sync_token=str(initial_token) if initial_token else None,
            total_remote_count=total,
            initial_crawl_done=False,
            crawl_offset=resume_base_offset if is_resuming else 0,
            preserve_sync_token=preserve_token,
        )

        get_at = getattr(all_album, "_get_photos_at", None)
        seen = _RecentIds(CRAWL_SEEN_WINDOW)
        eager_queued = 0
        pinned_count = 0
        pages_fetched = 0
        rewinds = 0
        pending_rows: list[AssetRow] = []
        pending_eager: list[tuple[str, int]] = []
        pending_commit_offset: int | None = None

        def _flush_pending(commit_offset: int | None) -> None:
            if not pending_rows and commit_offset is None:
                return
            upserted, dels = self._upsert_asset_batch(
                pending_rows,
                zone_name=zone_name,
                crawl_offset=commit_offset,
            )
            pending_rows.clear()
            self._note_catalog_change(upserted, 0, dels)
            if pending_eager:
                self._queue_fetches(
                    tier="thumb",
                    asset_ids=[aid for aid, _ in pending_eager],
                    priority=PRIO_EAGER_NEWEST,
                    order_ms=dict(pending_eager),
                )
                pending_eager.clear()

        def _fetch_page(page_offset: int) -> list[tuple[AssetRow, Any]] | None:
            try:
                if callable(get_at):
                    # Rank 0 is newest in CloudKit's CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted.
                    raw = list(get_at(page_offset, DirectionEnum.ASCENDING, CRAWL_PAGE_SIZE))
                elif page_offset > 0:
                    raw = []
                else:
                    raw = list(all_album.photos)
            except Exception as exc:
                if not self._sync_lost_session(exc):
                    code = "rate_limited" if isinstance(exc, PyiCloudAPIResponseException) else "network"
                    self._emit({"event": "error", "code": code, "message": redact_text(f"Crawl error: {_sync_error_text(exc)}")})
                return None
            page: list[tuple[AssetRow, Any]] = []
            for asset in raw:
                try:
                    page.append((_asset_to_row(asset, zone_name), asset))
                except Exception as exc:
                    self._log(f"Skipping malformed asset in {zone_name}: {exc}")
            return page

        def _fetch_aligned(want: int) -> tuple[list[tuple[AssetRow, Any]] | None, int]:
            """Fetch the page continuing the crawl at rank ``want``, rewinding over gaps."""
            nonlocal rewinds
            start = max(0, want - CRAWL_OVERLAP) if frontier is not None else want
            back = CRAWL_PAGE_SIZE
            while True:
                page = _fetch_page(start)
                if page is None or start == 0 or frontier is None or rewinds >= CRAWL_MAX_REWINDS:
                    return page, start
                first_ms = page[0][0].capture_epoch_ms if page else -1
                if page and (first_ms <= 0 or first_ms >= frontier):
                    return page, start
                # The page starts below the frontier (or past the end): rows moved up.
                rewinds += 1
                self._log(f"Crawl gap in {zone_name} at rank {start}; rewinding {back}")
                start = max(0, start - back)
                back *= 2

        def _ingest_page(page: list[tuple[AssetRow, Any]], *, pin_head: bool) -> None:
            nonlocal eager_queued, pinned_count, frontier
            for row, asset in page:
                if row.capture_epoch_ms > 0 and (frontier is None or row.capture_epoch_ms < frontier):
                    frontier = row.capture_epoch_ms
                if not row.asset_id or row.asset_id in seen:
                    continue
                seen.add(row.asset_id)
                should_pin = pin_head and pinned_count < PINNED_HEAD_ASSET_LIMIT
                is_eager = eager_queued < EAGER_THUMB_PREFETCH
                # Only assets about to be downloaded are kept in memory; caching every
                # crawled asset would just churn the LRU (and evict resolved downloads).
                if should_pin or is_eager:
                    self._cache_live_asset(row.asset_id, zone_name, asset, pin=should_pin)
                if should_pin:
                    pinned_count += 1
                pending_rows.append(row)
                if is_eager:
                    pending_eager.append((row.asset_id, row.capture_epoch_ms))
                    eager_queued += 1

        offset = 0
        skip_backfill = False

        # On resume (or upgraded DB bootstrap): fetch page 0 first (newest items) so fresh
        # phone photos appear immediately, then continue just before the stored position.
        if is_resuming:
            self._emit_sync_progress(
                zone_name,
                max(resume_base_offset, existing_zone_count),
                total,
                "crawl",
                force=True,
            )
            page0 = _fetch_page(0)
            if page0 is None:
                return
            pages_fetched += 1
            if page0:
                _ingest_page(page0, pin_head=True)
                _flush_pending(commit_offset=None)
            if not page0 or not callable(get_at) or len(page0) < max(1, CRAWL_PAGE_SIZE // 2):
                offset = len(page0)
                skip_backfill = True
            else:
                # Page 0 already fetched [0, len(page0)); never re-fetch page 0 twice.
                offset = max(len(page0), resume_base_offset)

        while not skip_backfill and not self._sync_stopping():
            synced = max(offset, existing_zone_count)
            self._emit_sync_progress(zone_name, min(synced, total) if total > 0 else synced, total, "crawl")

            page, start = _fetch_aligned(offset)
            if page is None:
                if pending_rows or pending_commit_offset is not None:
                    _flush_pending(commit_offset=pending_commit_offset)
                return

            if not page:
                break

            pages_fetched += 1
            is_first_page = start == 0
            _ingest_page(page, pin_head=start < PINNED_HEAD_ASSET_LIMIT)
            page_len = len(page)
            page = []
            wanted = offset
            offset = start + page_len
            if page_len < CRAWL_PAGE_SIZE and offset <= wanted:
                # A short page that didn't get past the overlap: nothing exists past the
                # frontier. (A full page that ends before `wanted` follows a rewind.)
                offset = max(offset, wanted)
                break
            pending_commit_offset = offset

            if is_first_page or len(pending_rows) >= DB_COMMIT_BATCH_SIZE:
                _flush_pending(commit_offset=pending_commit_offset)
                pending_commit_offset = None

            if pages_fetched % GC_COLLECT_EVERY_PAGES == 0:
                gc.collect()
            self._note_catalog_change(0)  # send held-back changes once they are due

            if not callable(get_at):
                break
            # A short page is the end unless the album still reports more assets; then
            # one more (empty or not) page decides.
            if page_len < max(1, CRAWL_PAGE_SIZE // 2) and (total <= 0 or offset >= total):
                break

        if pending_rows or pending_commit_offset is not None:
            _flush_pending(commit_offset=pending_commit_offset)
        self._flush_catalog_batch()

        if not self._sync_stopping():
            # Save initial_token (captured pre-crawl) so anything arriving during crawl is replayed.
            saved_token = initial_token or getattr(lib, "current_sync_token", None)
            final_synced = max(offset, existing_zone_count)
            self._emit_sync_progress(
                zone_name,
                min(final_synced, total) if total > 0 else final_synced,
                total,
                "crawl",
                force=True,
            )
            self.db.upsert_zone_state(
                zone_name,
                sync_token=str(saved_token) if saved_token else None,
                total_remote_count=max(total, final_synced),
                initial_crawl_done=True,
                crawl_offset=max(offset, total),
                preserve_sync_token=preserve_token,
                # A resumed pre-upgrade crawl holds rows the old parser stored without
                # kinds or details. Finishing later pages must not discard their repair.
                media_kinds_backfilled=not (existing_state and not existing_state.media_kinds_backfilled),
                details_backfilled=not (existing_state and not existing_state.details_backfilled),
            )
            if rewinds:
                self._log(f"Crawl of {zone_name} rewound {rewinds} time(s) over remote deletions")

    # ------------------------------------------------------------------
    # iCloud User Albums & Folders (CPLAlbum + CPLContainerRelation)
    # ------------------------------------------------------------------
    def _discover_user_albums(
        self, zone_name: str, lib: Any,
    ) -> tuple[set[str], list[tuple[str, Any]], bool] | None:
        """Publish album/folder titles without waiting for photos or memberships.

        Also says whether the listing showed every album the catalog keeps."""
        if self._sync_stopping():
            return None
        # Discovery is not a completed membership sync. Keep interrupted/failed
        # work retryable even when the library's changes token has advanced.
        self.db.upsert_zone_state(
            USER_ALBUMS_SYNC_SENTINEL, sync_token=None, total_remote_count=0,
            initial_crawl_done=False,
        )
        self._emit_sync_progress(zone_name, 0, 0, "albums", force=True)
        root_sentinel = "----Root-Folder----"
        album_rows: list[AlbumRow] = []
        albums_to_populate: list[tuple[str, Any]] = []

        try:
            fetch_records = getattr(lib, "_fetch_album_records", None)
            convert_rec = getattr(lib, "_convert_record_to_album", None)
            if callable(fetch_records):
                raw_records = list(fetch_records() or [])
                seen_ids: set[str] = set()
                for idx, rec in enumerate(raw_records):
                    if self._sync_stopping():
                        return None
                    rec_id = str(
                        getattr(rec, "recordName", None)
                        or (rec.get("recordName") if isinstance(rec, dict) else "")
                        or ""
                    )
                    if not rec_id or rec_id == root_sentinel or rec_id in seen_ids:
                        continue
                    if bool(_field_val(rec, "isDeleted", False)):
                        continue
                    raw_type = _field_val(rec, "albumType", AlbumTypeEnum.ALBUM.value)
                    try:
                        atype = int(raw_type)
                    except (TypeError, ValueError):
                        atype = AlbumTypeEnum.ALBUM.value
                    if atype == AlbumTypeEnum.SMART_ALBUM.value:
                        continue
                    title = _decode_b64_text(_field_val(rec, "albumNameEnc", None))
                    if title is None:
                        continue
                    seen_ids.add(rec_id)
                    parent_raw = str(_field_val(rec, "parentId", "") or "")
                    parent_id = "" if parent_raw == root_sentinel else parent_raw
                    pos_raw = _field_val(rec, "position", idx)
                    try:
                        position = int(pos_raw)
                    except (TypeError, ValueError):
                        position = idx
                    sort_asc_raw = _field_val(rec, "sortAscending", 1)
                    sort_asc = int(sort_asc_raw) == 1 if sort_asc_raw is not None else True
                    change_tag = str(
                        getattr(rec, "recordChangeTag", None)
                        or (rec.get("recordChangeTag") if isinstance(rec, dict) else "")
                        or ""
                    )
                    mod_ms = (
                        _coerce_epoch_ms(_field_val(rec, "userModificationDate", None))
                        or _coerce_epoch_ms(_field_val(rec, "recordModificationDate", None))
                        or _coerce_epoch_ms(getattr(getattr(rec, "modified", None), "timestamp", None))
                    )
                    kind = "folder" if atype == AlbumTypeEnum.FOLDER.value else "album"
                    album_rows.append(
                        AlbumRow(
                            source_id="icloud",
                            album_id=rec_id,
                            zone_name=zone_name,
                            kind=kind,
                            title=title,
                            parent_id=parent_id,
                            position=position,
                            sort_ascending=sort_asc,
                            sync_tag=change_tag,
                            updated_epoch_ms=mod_ms,
                        )
                    )
                    if kind == "album" and callable(convert_rec):
                        converted = convert_rec(rec)
                        if converted is not None:
                            albums_to_populate.append((rec_id, converted))
            else:
                # Fallback for simplified libraries/mocks exposing lib.albums directly.
                raw_albums = getattr(lib, "albums", None)
                if raw_albums is None:
                    return None
                iter_vals = raw_albums.values() if isinstance(raw_albums, dict) else raw_albums
                for idx, alb in enumerate(iter_vals):
                    if self._sync_stopping():
                        return None
                    cls_name = type(alb).__name__
                    if cls_name == "SmartPhotoAlbum":
                        continue
                    aid = str(getattr(alb, "id", "") or "")
                    title = str(getattr(alb, "name", "") or "")
                    if not aid or aid == root_sentinel or not title:
                        continue
                    parent_raw = str(getattr(alb, "parent_id", "") or "")
                    parent_id = "" if parent_raw == root_sentinel else parent_raw
                    kind = "folder" if cls_name == "PhotoAlbumFolder" or bool(getattr(alb, "is_folder", False)) else "album"
                    mod_ms = _coerce_epoch_ms(getattr(alb, "_record_modification_date", None))
                    album_rows.append(
                        AlbumRow(
                            source_id="icloud",
                            album_id=aid,
                            zone_name=zone_name,
                            kind=kind,
                            title=title,
                            parent_id=parent_id,
                            position=int(getattr(alb, "position", idx) or idx),
                            sync_tag=str(getattr(alb, "record_change_tag", "") or ""),
                            updated_epoch_ms=mod_ms,
                        )
                    )
                    if kind == "album":
                        albums_to_populate.append((aid, alb))
        except Exception as exc:
            if self._sync_lost_session(exc):
                return None
            # The albums wait for the next sync, which lists them again; the photos still sync.
            self._log(f"Album listing failed in {zone_name}: {exc}")
            self._emit({"event": "error", "code": "network", "message": redact_text(f"Album sync error: {_sync_error_text(exc)}")})
            return None

        if self._sync_stopping():
            return None
        # The listing's index can lag an album by seconds, as it does one Chitra just created
        # (#272). An album it leaves out goes only once a lookup by name says it is gone.
        listed = {a.album_id for a in album_rows}
        unlisted = [aid for aid in self.db.get_album_sync_tags("icloud") if aid not in listed]
        gone: set[str] = set()
        if unlisted:
            try:
                answers = _records_gone(lib, zone_name, unlisted)
                gone = {aid for aid in unlisted if answers.get(aid)}
            except Exception as exc:
                if self._sync_lost_session(exc):
                    return None
                self._log(f"Album lookup failed in {zone_name}: {exc}")
        if self._sync_stopping():
            return None
        changed = self.db.sync_albums_metadata("icloud", album_rows, gone=gone)
        if changed > 0:
            self._emit({"event": "albums_updated"})
        # Every album kept takes relations, the unlisted too: once listed, an album already
        # known gets no rewind. Ids of folders among them match no relation.
        active_album_ids = set(self.db.get_album_sync_tags("icloud"))
        return active_album_ids, albums_to_populate, set(unlisted) <= gone

    def _drop_added_members_gone(self, zone_name: str, lib: Any) -> bool | None:
        """Take the photos Chitra added out of the albums iCloud says they have left.

        An album's listing can leave out a photo whose relation iCloud stored (#303), so for a
        photo no listing has shown yet, the relation itself is looked up, as for an album (#272).
        Asked before the crawl, for every album at once: a photo added meanwhile is kept, and one
        removed meanwhile comes with another album change. Returns whether iCloud answered for
        all of them, or None if the session was lost.
        """
        awaiting = {f"{asset_id}-IN-{album_id}": (album_id, asset_id)
                    for album_id, asset_id in self.db.members_awaiting_listing()}
        if not awaiting:
            return True
        try:
            answers = _records_gone(lib, zone_name, list(awaiting))
        except Exception as exc:
            if self._sync_lost_session(exc):
                return None
            self._log(f"Album member lookup failed in {zone_name}: {exc}")
            return False
        gone = [member for name, member in awaiting.items() if answers.get(name)]
        if self.db.merge_album_relations("icloud", [], gone)[0] > 0:
            self._emit({"event": "albums_updated"})
        return awaiting.keys() <= answers.keys()

    def _sync_user_albums(
        self,
        zone_name: str,
        lib: Any,
        *,
        has_shared_library: bool = False,
        mode: str = "incremental",
        discovered: tuple[set[str], list[tuple[str, Any]], bool] | None = None,
    ) -> None:
        """Populate memberships after the top-level album structure is visible."""
        if self._sync_stopping():
            return
        if discovered is None:
            discovered = self._discover_user_albums(zone_name, lib)
        if discovered is None or self._sync_stopping():
            return
        active_album_ids, listed_albums, settled = discovered
        # Only the albums that changed since their members were read, so an interrupted pass goes
        # on where it stopped and one that keeps failing doesn't bring the others back.
        pending = self.db.albums_with_members_pending()
        albums_to_populate = [(aid, album) for aid, album in listed_albums if aid in pending]
        unchanged = [aid for aid, _album in listed_albums if aid not in pending]
        changed = 0
        cover_ids: list[str] = []

        if albums_to_populate:
            self._emit_sync_progress(zone_name, 0, len(albums_to_populate), "albums", force=True)

        # Until the listing shows every album kept, the next sync runs album sync again: the
        # change that brought this one (a deletion, photos added to an album the listing lags)
        # won't come again, and an album only a lookup kept had no members crawled. The same goes
        # for a photo Chitra added that iCloud gave no clear answer about.
        added_settled = self._drop_added_members_gone(zone_name, lib)
        if added_settled is None:
            return
        all_members_ok = settled and added_settled
        for idx, (album_id, album_obj) in enumerate(albums_to_populate):
            if self._sync_stopping():
                all_members_ok = False
                break
            try:
                members, extra_rows = self._crawl_album_members(album_obj, zone_name, source_id="icloud")
                if extra_rows:
                    for start in range(0, len(extra_rows), DB_COMMIT_BATCH_SIZE):
                        u, d = self._upsert_asset_batch(extra_rows[start : start + DB_COMMIT_BATCH_SIZE])
                        self._note_catalog_change(u, 0, d)
                n_chg, cover_id = self.db.replace_album_members(
                    "icloud",
                    album_id,
                    members,
                    only_replace_zone=zone_name if has_shared_library else None,
                )
                changed += n_chg
                if cover_id:
                    cover_ids.append(cover_id)
            except Exception as exc:
                all_members_ok = False
                if self._sync_lost_session(exc):
                    return
                self._log(f"Album member sync failed for {album_id}: {exc}")
            self._emit_sync_progress(zone_name, idx + 1, len(albums_to_populate), "albums")

        if unchanged and not self._sync_stopping():  # a cover may have been deleted since
            changed += self.db.refresh_album_summaries("icloud", unchanged, self._sync_stopping)[0]
        if changed > 0:
            self._emit({"event": "albums_updated"})
        if cover_ids:
            self._queue_fetches(tier="thumb", asset_ids=cover_ids, priority=PRIO_EAGER_NEWEST)

        # For iCloud Shared Library accounts, PrimarySync's CPLContainerRelationLiveByAssetDate
        # index omits relations whose CPLAsset lives in SharedSync-*. Scan PrimarySync's
        # changes/zone with minimal desiredKeys (resumable & token-checkpointed) so all
        # Shared Library album memberships sync completely and update incrementally thereafter.
        if has_shared_library and active_album_ids and not self._sync_stopping():
            self._sync_primary_album_relations(
                zone_name, lib, active_album_ids=active_album_ids, mode=mode
            )

        if all_members_ok and not self._sync_stopping():
            self.db.upsert_zone_state(
                USER_ALBUMS_SYNC_SENTINEL, sync_token=None, total_remote_count=0,
                initial_crawl_done=True,
            )

    def _sync_primary_album_relations(
        self,
        zone_name: str,
        lib: Any,
        *,
        active_album_ids: set[str],
        mode: str = "incremental",
    ) -> None:
        """Backfill or incrementally sync CPLContainerRelation records from PrimarySync changes/zone."""
        service = getattr(lib, "service", None)
        session = getattr(service, "session", None)
        endpoint = getattr(service, "service_endpoint", None)
        if session is None or not callable(getattr(session, "post", None)) or not endpoint:
            return
        zone_id = getattr(lib, "zone_id", None)
        if not isinstance(zone_id, dict):
            return

        state = self.db.get_zone_state(ALBUM_RELATIONS_ZONE_KEY)
        sync_token: str | None = None
        if mode != "full" and state is not None and state.sync_token:
            sync_token = state.sync_token

        params_dict = getattr(service, "params", None) or {}
        url = f"{endpoint}/changes/zone?{urlencode(params_dict)}" if params_dict else f"{endpoint}/changes/zone"

        pending_ops: dict[tuple[str, str], AlbumMemberRow | None] = {}
        pages_since_flush = 0
        pages_total = 0
        last_token = sync_token

        def _flush_relations(done: bool) -> None:
            nonlocal pages_since_flush
            upserts = [(cid, row) for (cid, _iid), row in pending_ops.items() if row is not None]
            deletes = [(cid, iid) for (cid, iid), row in pending_ops.items() if row is None]
            chg, covers = self.db.merge_album_relations("icloud", upserts, deletes)
            pending_ops.clear()
            self.db.upsert_zone_state(
                ALBUM_RELATIONS_ZONE_KEY,
                sync_token=last_token,
                total_remote_count=pages_total,
                initial_crawl_done=done,
            )
            pages_since_flush = 0
            if chg > 0:
                self._emit({"event": "albums_updated"})
            if covers:
                self._queue_fetches(
                    tier="thumb", asset_ids=list(covers.values()), priority=PRIO_EAGER_NEWEST
                )

        self._emit_sync_progress(zone_name, 0, 0, "albums", force=True)
        try:
            while not self._sync_stopping():
                zone_req: dict[str, Any] = {
                    "zoneID": zone_id,
                    "resultsLimit": 500,
                    "desiredKeys": [
                        "containerId",
                        "itemId",
                        "position",
                        "isKeyAsset",
                        "isDeleted",
                        "addedDate",
                    ],
                }
                if last_token:
                    zone_req["syncToken"] = last_token

                resp = session.post(
                    url,
                    json={"zones": [zone_req]},
                    headers={"Content-Type": "text/plain"},
                    timeout=(15, 60),
                )
                payload = resp.json() if hasattr(resp, "json") else resp
                zones = payload.get("zones") if isinstance(payload, dict) else None
                if not isinstance(zones, list) or not zones:
                    break
                z = zones[0]
                if not isinstance(z, dict):
                    break
                if z.get("serverErrorCode"):
                    # Stale token on changes/zone -> restart cleanly from beginning once.
                    if last_token is not None:
                        self._log(
                            f"Album relation token stale ({z.get('serverErrorCode')}); resetting cursor"
                        )
                        last_token = None
                        pending_ops.clear()
                        continue
                    self._log(f"Album relation changes/zone error: {z.get('serverErrorCode')}")
                    return

                for rec in z.get("records") or ():
                    if not isinstance(rec, dict):
                        continue
                    rname = str(rec.get("recordName") or "")
                    is_deleted = bool(rec.get("deleted", False))
                    rt = str(rec.get("recordType") or "")
                    if is_deleted:
                        parsed = _parse_relation_record_name(rname)
                        if parsed is not None:
                            item_id, container_id = parsed
                            if container_id in active_album_ids:
                                pending_ops[(container_id, item_id)] = None
                        continue
                    if rt != "CPLContainerRelation":
                        continue
                    cid = str(_field_val(rec, "containerId", "") or "")
                    iid = str(_field_val(rec, "itemId", "") or "")
                    if not cid or not iid:
                        parsed = _parse_relation_record_name(rname)
                        if parsed is not None:
                            iid = iid or parsed[0]
                            cid = cid or parsed[1]
                    if not cid or not iid or cid not in active_album_ids:
                        continue
                    if bool(_field_val(rec, "isDeleted", False)):
                        pending_ops[(cid, iid)] = None
                        continue
                    pos_raw = _field_val(rec, "position", 0)
                    try:
                        pos = int(pos_raw)
                    except (TypeError, ValueError):
                        pos = 0
                    added_ms = _coerce_epoch_ms(_field_val(rec, "addedDate", None))
                    is_key = bool(_field_val(rec, "isKeyAsset", False))
                    pending_ops[(cid, iid)] = AlbumMemberRow(
                        asset_id=iid,
                        position=pos,
                        added_epoch_ms=added_ms,
                        is_key_asset=is_key,
                    )

                new_token = z.get("syncToken")
                more_coming = bool(z.get("moreComing", False))
                if new_token:
                    last_token = str(new_token)
                pages_total += 1
                pages_since_flush += 1

                if not more_coming:
                    _flush_relations(done=True)
                    chg_all, covers_all = self.db.refresh_album_summaries("icloud", stopping=self._sync_stopping)
                    if chg_all > 0:
                        self._emit({"event": "albums_updated"})
                    if covers_all:
                        self._queue_fetches(
                            tier="thumb",
                            asset_ids=list(covers_all.values()),
                            priority=PRIO_EAGER_NEWEST,
                        )
                    break

                if pages_since_flush >= ALBUM_RELATIONS_FLUSH_PAGES:
                    _flush_relations(done=False)
                    self.db.pace_bulk_write()
                    self._emit_sync_progress(zone_name, pages_total, 0, "albums")
        except Exception as exc:
            if pending_ops:
                try:
                    _flush_relations(done=False)
                except Exception:
                    pass
            if self._sync_lost_session(exc):
                return
            self._log(f"Album relation backfill failed in {zone_name}: {exc}")

    def _crawl_album_members(
        self,
        album_obj: Any,
        zone_name: str,
        *,
        source_id: str,
        cache_live: bool = False,
        cache_shared_urls: bool = False,
        page_size: int = CRAWL_PAGE_SIZE,
        expected_total: int | None = None,
    ) -> tuple[list[AlbumMemberRow], list[AssetRow]]:
        members: list[AlbumMemberRow] = []
        extra_rows: list[AssetRow] = []
        seen: set[str] = set()
        get_at = getattr(album_obj, "_get_photos_at", None)
        direction = getattr(album_obj, "direction", DirectionEnum.ASCENDING)
        offset = 0
        pos = 0

        while not self._sync_stopping():
            if callable(get_at):
                page = list(get_at(offset, direction, page_size))
            elif offset == 0:
                page = list(getattr(album_obj, "photos", None) or album_obj)
            else:
                page = []
            if not page:
                break

            page_unique_ids: set[str] = set()
            new_in_page = 0
            for asset in page:
                aid = str(getattr(asset, "asset_id", None) or getattr(asset, "id", "") or "")
                if not aid:
                    continue
                page_unique_ids.add(aid)
                if aid in seen:
                    continue
                seen.add(aid)
                new_in_page += 1
                asset_rec = getattr(asset, "asset_record", None) or {}
                is_key = bool(_field_val(asset_rec, "isKeyAsset", False))
                added_ms = 0
                try:
                    row = _asset_to_row(asset, zone_name, source_id=source_id)
                    added_ms = row.added_epoch_ms
                    extra_rows.append(row)
                    if cache_shared_urls:
                        self._cache_shared_stream_asset(row.asset_id, zone_name, asset)
                    elif cache_live:
                        self._cache_live_asset(row.asset_id, zone_name, asset, pin=False)
                except Exception as exc:
                    self._log(f"Skipping malformed album asset {aid}: {exc}")
                members.append(
                    AlbumMemberRow(
                        asset_id=aid,
                        position=pos,
                        added_epoch_ms=added_ms,
                        is_key_asset=is_key,
                    )
                )
                pos += 1

            if not callable(get_at) or new_in_page == 0:
                break
            # Advance by unique assets in this page (handles SharedStream duplicate-master
            # Cartesian yields without skipping records, and PrimarySync's 3-record-per-item
            # CPLContainerRelation pages that return 66 assets for results_limit=200).
            offset += len(page_unique_ids)
            if expected_total is not None and offset >= expected_total:
                break

        # Callers replace membership atomically and may checkpoint the current ctag.
        # Never let cancellation turn a partial crawl into a completed album.
        if self._sync_stopping():
            raise InterruptedError("Album crawl interrupted")
        return members, extra_rows

    # ------------------------------------------------------------------
    # iCloud Shared Albums (PhotoStreamLibrary)
    # ------------------------------------------------------------------
    def _discover_shared_albums(self, shared_lib: Any) -> dict[str, Any] | None:
        if self._sync_stopping():
            return None
        self._emit_sync_progress("SharedStream", 0, 0, "albums", force=True)
        try:
            refresh_fn = getattr(shared_lib, "refresh_albums", None)
            albums_container = refresh_fn() if callable(refresh_fn) else getattr(shared_lib, "albums", None)
            if albums_container is None:
                return None
            shared_albums = list(albums_container.values() if isinstance(albums_container, dict) else albums_container)
        except Exception as exc:
            if self._sync_lost_session(exc):
                return None
            self._log(f"Shared Albums listing failed: {exc}")
            return None

        album_rows: list[AlbumRow] = []
        album_map: dict[str, Any] = {}
        for idx, alb in enumerate(shared_albums):
            aid = str(getattr(alb, "id", "") or "")
            title = str(getattr(alb, "name", "") or "")
            if not aid or not title:
                continue
            album_map[aid] = alb
            album_rows.append(
                AlbumRow(
                    source_id="icloud_shared",
                    album_id=aid,
                    zone_name=f"SharedStream:{aid}",
                    kind="shared",
                    title=title,
                    parent_id="",
                    position=idx,
                    sync_tag="",
                    updated_epoch_ms=_coerce_epoch_ms(getattr(alb, "creation_date", None)),
                )
            )

        if self._sync_stopping():
            return None
        self.db.ensure_shared_albums_source()
        with self._state_lock:
            self._shared_stream_albums = album_map

        # Chitra makes no shared album, and their listing is never behind.
        listed = {a.album_id for a in album_rows}
        meta_changed = self.db.sync_albums_metadata(
            "icloud_shared", album_rows,
            gone=[aid for aid in self.db.get_album_sync_tags("icloud_shared") if aid not in listed])
        if meta_changed > 0:
            self._emit({"event": "albums_updated"})

        return album_map

    def _sync_shared_albums(
        self, shared_lib: Any, *, mode: str = "incremental",
        discovered: dict[str, Any] | None = None,
    ) -> None:
        if self._sync_stopping():
            return
        if discovered is None:
            discovered = self._discover_shared_albums(shared_lib)
        if discovered is None or self._sync_stopping():
            return
        album_map = discovered
        existing_tags = self.db.get_album_sync_tags("icloud_shared")
        v2_state = self.db.get_zone_state(SHARED_STREAM_SYNC_SENTINEL, source_id="icloud_shared")
        need_count_verify = mode == "full" or v2_state is None or not v2_state.initial_crawl_done
        existing_counts = self.db.get_album_counts("icloud_shared") if need_count_verify else {}

        all_ok = True
        for aid, alb in album_map.items():
            if self._sync_stopping():
                all_ok = False
                break
            ctag = str(getattr(alb, "_album_ctag", "") or "")
            remote_len: int | None = None
            if mode != "full" and ctag and existing_tags.get(aid) == ctag:
                if need_count_verify and callable(getattr(alb, "_get_len", None)):
                    try:
                        remote_len = int(alb._get_len())
                    except Exception:
                        remote_len = None
                    if remote_len is None or remote_len == existing_counts.get(aid, 0):
                        continue
                else:
                    continue
            elif callable(getattr(alb, "_get_len", None)):
                try:
                    remote_len = int(alb._get_len())
                except Exception:
                    remote_len = None

            zone_name = f"SharedStream:{aid}"
            try:
                members, asset_rows = self._crawl_album_members(
                    alb,
                    zone_name,
                    source_id="icloud_shared",
                    cache_live=True,
                    cache_shared_urls=True,
                    page_size=SHARED_STREAM_CRAWL_PAGE_SIZE,
                    expected_total=remote_len,
                )
                for start in range(0, len(asset_rows), DB_COMMIT_BATCH_SIZE):
                    self._upsert_asset_batch(asset_rows[start : start + DB_COMMIT_BATCH_SIZE])
                n_chg, cover_id = self.db.replace_album_members(
                    "icloud_shared", aid, members, sync_tag=ctag
                )
                if n_chg > 0:
                    self._emit({"event": "albums_updated"})
                if cover_id:
                    self._queue_fetches(
                        tier="thumb", asset_ids=[cover_id], priority=PRIO_EAGER_NEWEST
                    )
            except Exception as exc:
                all_ok = False
                if self._sync_lost_session(exc):
                    return
                self._log(f"Shared Album sync failed for {aid}: {exc}")

        if all_ok and not self._sync_stopping() and need_count_verify:
            self.db.upsert_zone_state(
                SHARED_STREAM_SYNC_SENTINEL,
                sync_token=None,
                total_remote_count=len(album_map),
                initial_crawl_done=True,
                source_id="icloud_shared",
            )

    def _queue_missing_album_covers(self) -> None:
        """Queue thumbnail fetches for any active album covers not yet cached on disk."""
        covers = self.db.list_album_cover_assets()
        missing: list[str] = []
        order_ms: dict[str, int] = {}
        for info in covers:
            aid = str(info.get("asset_id") or "")
            if not aid:
                continue
            cache_key, ext, _ = _cache_plan_for_info(aid, "thumb", info)
            abs_path = self.cache_dir / sharded_rel_path("thumb", cache_key, ext)
            if abs_path.is_file() and abs_path.stat().st_size > 0:
                continue
            missing.append(aid)
            order_ms[aid] = int(info.get("capture_epoch_ms") or 0)
        if missing:
            self._queue_fetches(
                tier="thumb",
                asset_ids=missing,
                priority=PRIO_EAGER_NEWEST,
                order_ms=order_ms,
            )

    # ------------------------------------------------------------------
    # Resumable media types backfill for pre-v8 synced zones
    # ------------------------------------------------------------------
    def _backfill_zone_media_kinds(self, zone_name: str, lib: Any, state: ZoneState) -> None:
        """Look up every asset of the zone once, LOOKUP_BATCH_ASSETS at a time, for its media types.

        A rowid cursor is saved with every batch, so an interrupted pass resumes where it
        stopped. It gives way to a queued sync between batches; that sync, or a later one,
        goes on from the saved cursor.

        Bits the asset record can't carry (video, Live Photo) were set by migration 008 or by
        sync and are kept. GIFs are the one kind only the master record shows, so the masters
        of ``.gif`` files are looked up in the same request and their itemType decides.
        """
        client = getattr(_all_photos(lib), "_client", None)
        if client is None or not hasattr(client, "lookup"):
            self.db.update_asset_media_kinds(
                [], zone_name=zone_name,
                last_rowid=state.media_kinds_backfill_rowid, done=True,
            )
            return

        zone_id_req = _make_zone_id_req(getattr(lib, "zone_id", None), fallback_zone_name=zone_name)
        cursor_rowid = state.media_kinds_backfill_rowid
        total_updated = 0

        while not self._sync_stopping() and self._sync_next_mode is None:
            batch = self.db.list_assets_for_media_kinds(zone_name, cursor_rowid, LOOKUP_BATCH_ASSETS)
            if not batch:
                self.db.update_asset_media_kinds(
                    [], zone_name=zone_name,
                    last_rowid=cursor_rowid, done=True,
                )
                break
            last_rowid = batch[-1][0]
            # Several assets can share a master, so map each asset to its own.
            gif_master_of = {aid: mid for _, aid, mid, name in batch if mid and name.lower().endswith(".gif")}
            try:
                resp = client.lookup(
                    record_names=[aid for _, aid, _, _ in batch] + sorted(set(gif_master_of.values())),
                    zone_id=zone_id_req,
                    desired_keys=MEDIA_KIND_KEYS,
                )
                records = list(getattr(resp, "records", None) or [])
            except Exception as exc:
                if self._sync_lost_session(exc):
                    return
                self._log(f"Media type backfill lookup failed in {zone_name}: {exc}")
                return

            by_name: dict[str, Any] = {}
            for rec in records:
                code = getattr(rec, "serverErrorCode", None) or (
                    rec.get("serverErrorCode") if isinstance(rec, dict) else None
                )
                if code in RETRYABLE_RECORD_ERRORS:
                    # Throttled inside a successful response: stop before the cursor
                    # moves, so the next sync looks this batch up again.
                    self._log(f"Media type backfill paused in {zone_name}: records/lookup {code}")
                    return
                if code or getattr(rec, "deleted", None):
                    continue  # e.g. deleted since: nothing to classify
                rname = str(
                    getattr(rec, "recordName", None)
                    or (rec.get("recordName") if isinstance(rec, dict) else "")
                    or ""
                )
                if rname:
                    by_name[rname] = rec
            updates: list[tuple[int, int, str, str]] = []
            for _, aid, _, _ in batch:
                rec = by_name.get(aid)
                if rec is None:
                    continue
                keep = MEDIA_KINDS_NOT_FROM_ASSET
                kinds = _asset_record_kinds(rec)
                master = by_name.get(gif_master_of.get(aid, ""))
                if master is not None:
                    keep &= ~MEDIA_ANIMATED
                    kinds |= _master_record_kinds(master)
                updates.append((kinds, keep, "icloud", aid))

            done = len(batch) < LOOKUP_BATCH_ASSETS
            updated = self.db.update_asset_media_kinds(
                updates, zone_name=zone_name, last_rowid=last_rowid, done=done
            )
            # Per batch, so the UI hears about committed rows even if a later batch fails. Also
            # with none, which sends changes held back earlier once they are due.
            self._note_catalog_change(0, updated, 0)
            total_updated += updated
            self._step_background(len(batch))
            self.db.pace_bulk_write()
            cursor_rowid = last_rowid
            if done:
                break

        if total_updated > 0:
            self._log(f"Backfilled media types of {total_updated} item(s) in {zone_name}")

    # ------------------------------------------------------------------
    # Resumable asset details backfill for zones synced before migration 017
    # ------------------------------------------------------------------
    def _backfill_zone_details(self, zone_name: str, lib: Any, state: ZoneState) -> None:
        """Look up every asset of the zone and its master once, LOOKUP_BATCH_ASSETS assets at
        a time, for asset_details. Resumes and gives way like the media types pass above.

        An asset whose record or master didn't come back is passed over:
        its details aren't known, and a delta may have stored them already.

        Nothing on screen depends on the rows, so the UI isn't told about them.
        """
        client = getattr(_all_photos(lib), "_client", None)
        cursor_rowid = state.details_backfill_rowid
        if client is None or not hasattr(client, "lookup"):
            self.db.store_backfilled_details([], zone_name=zone_name, last_rowid=cursor_rowid, done=True)
            return

        zone_id_req = _make_zone_id_req(getattr(lib, "zone_id", None), fallback_zone_name=zone_name)
        stored = 0
        done = False
        while not done and not self._sync_stopping() and self._sync_next_mode is None:
            batch = self.db.list_assets_for_details(zone_name, cursor_rowid, LOOKUP_BATCH_ASSETS)
            by_name: dict[str, Any] = {}
            if batch:
                # Several assets can share a master, so each name is asked for once.
                names = dict.fromkeys(name for _, aid, mid in batch for name in (aid, mid) if name)
                try:
                    resp = client.lookup(record_names=list(names), zone_id=zone_id_req, desired_keys=DETAIL_KEYS)
                except Exception as exc:
                    if not self._sync_lost_session(exc):
                        self._log(f"Details backfill lookup failed in {zone_name}: {exc}")
                    return
                for rec in getattr(resp, "records", None) or []:
                    code = getattr(rec, "serverErrorCode", None)
                    if code in RETRYABLE_RECORD_ERRORS:
                        # Before the cursor moves, so the next sync looks this batch up again.
                        self._log(f"Details backfill paused in {zone_name}: records/lookup {code}")
                        return
                    if not code and not getattr(rec, "deleted", None):  # a tombstone has no fields
                        by_name[str(getattr(rec, "recordName", ""))] = rec
                cursor_rowid = batch[-1][0]

            updates = [(aid, _asset_details(by_name[aid], by_name.get(mid))) for _, aid, mid in batch
                       if aid in by_name and (not mid or mid in by_name)]
            done = len(batch) < LOOKUP_BATCH_ASSETS
            self.db.store_backfilled_details(updates, zone_name=zone_name, last_rowid=cursor_rowid, done=done)
            self._step_background(len(batch))
            self.db.pace_bulk_write()
            stored += len(updates)

        if stored:
            self._log(f"Backfilled details of {stored} item(s) in {zone_name}")

    # ------------------------------------------------------------------
    # People and their face crops (019, #446)
    # ------------------------------------------------------------------
    def _backfill_people(self, zone_name: str, lib: Any, state: ZoneState) -> None:
        """Read the zone's people and face crops from the stored position to the end, then
        download the crops that aren't on disk.

        Both the first reading and every later change come this way: a delta names the
        records that changed but not their fields, so it only marks the zone. Each page is
        stored with its position. Resumes and gives way like the passes above.

        Crops are downloaded here, one at a time, rather than through the download queue:
        they are tiny, and nothing waits for them.
        """
        client = getattr(_all_photos(lib), "_client", None)
        if not callable(getattr(client, "iter_changes", None)):
            self.db.people_done(zone_name)
            return
        token = state.people_sync_token
        pages = client.iter_changes(zone_req=CKZoneChangesZoneReq(
            zoneID=CKZoneID(**lib.zone_id), syncToken=token,
            desiredRecordTypes=list(PEOPLE_RECORD_TYPES), desiredKeys=PEOPLE_KEYS))
        failed: set[str] = set()  # crops to try again at a later sync
        more, read = True, False
        while more:
            if self._people_interrupted(failed):
                return
            try:
                page = next(pages, None)
            except Exception as exc:
                if not self._sync_lost_session(exc):
                    self._log(f"Reading people failed in {zone_name}: {exc}")
                    if token and not read and not _is_transient_error(exc):
                        # Maybe the position is too old. Reading again from the start updates
                        # and adds, and deletes nobody.
                        self.db.owe_people(zone_name, from_start=True)
                return
            if page is None:  # an answer without the zone
                return
            people, crops, gone = [], [], []
            urls: dict[str, str | None] = {}
            for rec in page.records:
                rtype = getattr(rec, "recordType", None)
                if getattr(rec, "serverErrorCode", None) in RETRYABLE_RECORD_ERRORS:
                    self._log(f"Reading people paused in {zone_name}: {rec.serverErrorCode}")
                    return
                if getattr(rec, "deleted", None):
                    gone.append(rec.recordName)
                elif rtype == "CPLPerson":
                    people.append(_person_row(rec))
                elif rtype == "CPLFaceCrop":
                    crops.append(_face_crop_row(rec))
                    urls[rec.recordName] = _extract_record_download_url(rec, FACE_CROP_FILE_KEY)
            # In this order: a deleted person takes the crops they still have, not one the page
            # gives to someone else, and an interruption before the last step repeats the page.
            # The app is told of a page only if it shows someone in it (#466), before or after: each
            # time it reads all its counts, and most people in a library have no name.
            names = [p.person_id for p in people] + [c.crop_id for c in crops] + gone
            shown = self.db.shows_people(names)
            if people or crops:
                self.db.store_people(people, crops)
                shown = shown or self.db.shows_people(names)
            self._delete_people(gone)
            self._note_catalog_change(0, len(names) if shown else 0)
            missing = self.db.people_page_stored(zone_name, page.syncToken, urls)
            self.db.pace_bulk_write()
            read, more = True, bool(page.moreComing)
            self._download_face_crops(lib, zone_name, {c: urls[c] for c in missing}, failed)

        # What an earlier pass stored but didn't get to download. Those that failed before come
        # last, or a few that always fail would use up every pass.
        put_off = set(self._failed_face_crops)
        for retry in (False, True):
            after = ""
            while batch := self.db.uncached_face_crops(after, LOOKUP_BATCH_ASSETS):
                if self._people_interrupted(failed):
                    return
                after = batch[-1]
                wanted = [c for c in batch if (c in put_off) == retry]
                self._download_face_crops(lib, zone_name, dict.fromkeys(wanted), failed)
        if not failed and not self._people_interrupted(failed):
            self.db.people_done(zone_name)

    def _people_interrupted(self, failed: set[str]) -> bool:
        return self._sync_stopping() or self._sync_next_mode is not None or len(failed) >= FACE_CROP_MAX_FAILURES

    def _download_face_crops(self, lib: Any, zone_name: str, urls: dict[str, str | None], failed: set[str]) -> None:
        """Download each crop from its URL, or from a fresh one if it has none or it expired.

        A crop iCloud has no file for is passed over: asking at every sync wouldn't help. One
        that may work later joins ``failed``. The app is told once, of those of people it shows.
        """
        cached: list[str] = []
        try:
            self._download_each_face_crop(lib, zone_name, urls, failed, cached)
        finally:
            self._note_catalog_change(0, len(cached) if cached and self.db.shows_people(cached) else 0)

    def _download_each_face_crop(self, lib: Any, zone_name: str, urls: dict[str, str | None], failed: set[str],
                                 cached: list[str]) -> None:
        def fail(*crop_ids: str) -> None:
            failed.update(crop_ids)
            self._failed_face_crops.update(crop_ids)

        expired: list[str] = []
        for fresh in (False, True):
            if fresh:
                if not expired or self._people_interrupted(failed):
                    return
                urls = self._fresh_face_crop_urls(lib, zone_name, expired, fail)
            for crop_id, url in urls.items():
                if self._people_interrupted(failed):
                    return
                if not url:
                    expired.append(crop_id)
                    continue
                try:
                    resp = self._open_url_download_service(getattr(lib, "service", None), url)
                    written = self._stream_response_to_file(
                        resp, target=self.cache_dir / face_crop_rel_path(crop_id), asset_id=crop_id, tier="face", gen=0)
                except _ExpiredAssetUrlError:
                    expired.append(crop_id)
                    continue
                except Exception as exc:
                    self._log(f"Face crop download failed ({crop_id}): {exc}")
                    # Not for good: no answer, a server error, a timeout or throttling.
                    status = exc.http_status if isinstance(exc, _AssetHttpError) else 0
                    if not 400 <= status < 500 or status in (408, 429):
                        fail(crop_id)
                    continue
                if written:
                    self.db.face_crop_cached(crop_id)
                    cached.append(crop_id)
                    failed.discard(crop_id)
                    self._failed_face_crops.discard(crop_id)
                elif not self._stop_event.is_set():
                    fail(crop_id)

    def _fresh_face_crop_urls(self, lib: Any, zone_name: str, crop_ids: list[str],
                              fail: Callable[..., None]) -> dict[str, str]:
        """New download URLs, by crop; without the crops that have none."""
        client = _all_photos(lib)._client
        zone_id = _make_zone_id_req(getattr(lib, "zone_id", None), fallback_zone_name=zone_name)
        urls: dict[str, str] = {}
        per_request = 2 * LOOKUP_BATCH_ASSETS  # as many names as an asset lookup sends
        for start in range(0, len(crop_ids), per_request):
            names = crop_ids[start : start + per_request]
            try:
                resp = client.lookup(record_names=names, zone_id=zone_id, desired_keys=[FACE_CROP_FILE_KEY])
            except Exception as exc:
                if not self._sync_lost_session(exc):
                    self._log(f"Face crop lookup failed in {zone_name}: {exc}")
                fail(*names)
                break
            for rec in getattr(resp, "records", None) or ():
                if getattr(rec, "serverErrorCode", None) in RETRYABLE_RECORD_ERRORS:
                    fail(str(rec.recordName))
                elif url := _extract_record_download_url(rec, FACE_CROP_FILE_KEY):
                    urls[rec.recordName] = url
        return urls

    def _delete_people(self, record_names: list[str]) -> None:
        """iCloud deleted these records: drop the people and face crops among them, a person's
        crops included. The files go first, so an interruption leaves none without its row."""
        people, crops = self.db.people_named(record_names) if record_names else ([], [])
        if not people and not crops:
            return
        for crop_id in crops:
            try:
                (self.cache_dir / face_crop_rel_path(crop_id)).unlink(missing_ok=True)
            except OSError as exc:  # it must not hold up the sync; removing the library takes it
                self._log(f"Could not delete a face crop's file: {exc.strerror}")
        self.db.delete_people(people, crops)

    def _face_crops_lost(self, zone_name: str) -> bool:
        """Whether the user emptied the cache, so that the crops must be downloaded again."""
        return not (self.cache_dir / CACHE_TIER_DIRS["face"]).is_dir() and self.db.face_crops_lost(zone_name)

    # ------------------------------------------------------------------
    # Download queue
    # ------------------------------------------------------------------
    def _heap_for_tier(self, tier: str) -> list[tuple[int, int, int, str, str, int]]:
        return self._dl_heap if tier in ("thumb", "preview_source") else self._viewer_heap

    def _queue_fetches(
        self,
        *,
        tier: str,
        asset_ids: list[str],
        priority: int,
        order_ms: dict[str, int] | None = None,
    ) -> None:
        """Queue downloads; a re-request at a higher priority moves the item up at once.

        Viewer/export and on-screen requests are served first-come first-served;
        eager and background thumbnails newest capture first.
        """
        ids = list(dict.fromkeys(a for a in asset_ids if a))
        if not ids:
            return
        if priority >= PRIO_EAGER_NEWEST and order_ms is None:
            infos = self.db.lookup_assets_zone_batch(ids)
            order_ms = {aid: int((infos.get(aid) or {}).get("capture_epoch_ms") or 0) for aid in ids}
        target_heap = self._heap_for_tier(tier)
        with self._dl_cond:
            for aid in ids:
                key = (aid, tier)
                order = -int((order_ms or {}).get(aid, 0)) if priority >= PRIO_EAGER_NEWEST else 0
                st = self._fetch_state.get(key)
                if st is None:
                    if (
                        tier == "display"
                        and priority == PRIO_BACKGROUND
                        and self._read_ahead_downloads_locked() >= READ_AHEAD_DOWNLOADS
                    ):
                        continue
                    st = _Fetch(gen=next(self._dl_gen), prio=priority)
                    self._fetch_state[key] = st
                    heapq.heappush(target_heap, (priority, order, next(self._dl_seq), aid, tier, st.gen))
                elif st.active:
                    if st.cancelled and PRIO_EAGER_NEWEST <= priority < PRIO_EXPORT and tier in VIEWER_TIERS:
                        # The viewer read ahead a photo it just left: let the worker abandon
                        # it rather than hold it for a guess, so the next step finds it free.
                        continue
                    if st.cancelled:
                        # Cancelled mid-download and wanted again: the worker may already be
                        # abandoning it, so queue it once more when it finishes. Whoever
                        # wanted it before is gone: it is as urgent as this request.
                        st.cancelled = False
                        st.prio = priority
                        st.requeue_prio = priority
                    else:
                        # Already running, so nothing moves up; but if the user now waits
                        # for it (stepped onto a neighbour read ahead), uploads wait for it
                        # too, and so does a queuing again after a refused session.
                        st.prio = min(st.prio, priority)
                        if st.requeue_prio is not None:
                            st.requeue_prio = min(st.requeue_prio, priority)
                elif priority < st.prio:
                    # Supersede the queued entry; the old heap entry becomes stale.
                    st.gen = next(self._dl_gen)
                    st.prio = priority
                    heapq.heappush(target_heap, (priority, order, next(self._dl_seq), aid, tier, st.gen))
                    self._dl_stale += 1
            self._compact_heap_locked()
            self._dl_cond.notify_all()
        if tier in ("thumb", "preview_source"):
            self._wake_resolver()

    def _read_ahead_downloads_locked(self) -> int:
        """Display downloads waiting or running at background priority: the viewer's read-ahead."""
        return sum(
            1
            for (_, tier), st in self._fetch_state.items()
            if tier == "display" and st.prio == PRIO_BACKGROUND and not st.cancelled
        )

    def _cancel_fetches(self, *, tier: str, asset_ids: list[str]) -> None:
        with self._dl_cond:
            for aid in asset_ids:
                key = (aid, tier)
                st = self._fetch_state.get(key)
                if st is None:
                    continue
                if st.active:
                    st.cancelled = True
                    st.requeue_prio = None
                else:
                    del self._fetch_state[key]
                    self._dl_stale += 1
            self._compact_heap_locked()
            self._dl_cond.notify_all()  # an upload may wait for these (wait_for_onscreen_fetches)
        with self._resolve_cond:
            self._resolve_cond.notify_all()

    def _compact_heap_locked(self) -> None:
        if self._dl_stale < QUEUE_COMPACT_MIN_STALE or self._dl_stale < len(self._fetch_state):
            return
        for attr in ("_dl_heap", "_viewer_heap"):
            live = []
            for entry in getattr(self, attr):
                st = self._fetch_state.get((entry[3], entry[4]))
                if st is not None and not st.active and st.gen == entry[5]:
                    live.append(entry)
            heapq.heapify(live)
            setattr(self, attr, live)
        self._dl_stale = 0

    def _pop_fetch_locked(self, *, viewer_only: bool = False) -> tuple[str, str, int] | None:
        heap = self._viewer_heap if viewer_only else self._dl_heap
        while heap:
            head = heap[0]
            head_state = self._fetch_state.get((head[3], head[4]))
            if (head[4] == "preview_source" and head_state is not None and not head_state.active
                    and head_state.gen == head[5]
                    and sum(st.active for (_, tier), st in self._fetch_state.items() if tier == "preview_source")
                    >= max(1, THUMB_DOWNLOAD_WORKERS - 1)):
                # One existing thumbnail worker remains available for a newly
                # visible photo even when preparation CDN reads are stalled.
                return None
            if (viewer_only and head[0] >= PRIO_EAGER_NEWEST and head_state is not None
                    and not head_state.active and head_state.gen == head[5]
                    and sum(st.active for (_, tier), st in self._fetch_state.items() if tier in VIEWER_TIERS)
                    >= max(1, VIEWER_DOWNLOAD_WORKERS - 1)):
                # Read-ahead and `chitra export` never take the last free viewer worker: the
                # photo the user steps to always finds one.
                return None
            _prio, _order, _seq, aid, tier, gen = heapq.heappop(heap)
            st = self._fetch_state.get((aid, tier))
            if st is None or st.active or st.gen != gen:
                self._dl_stale = max(0, self._dl_stale - 1)
                continue
            st.active = True
            self._dl_active[aid] += 1
            return aid, tier, gen
        return None

    def _queue_head_ids_locked(self, limit: int) -> list[str]:
        """Assets being downloaded, then the next ``limit`` queued, in the order served."""
        out: list[str] = list(self._dl_active)
        for entry in heapq.nsmallest(limit + min(self._dl_stale, limit), self._dl_heap):
            st = self._fetch_state.get((entry[3], entry[4]))
            if st is not None and not st.active and st.gen == entry[5]:
                out.append(entry[3])
                if len(out) >= limit + len(self._dl_active):
                    break
        return out

    def fetches_pending(self) -> int:
        """Queued or active downloads (bounded by what the UI asked for and didn't cancel)."""
        with self._dl_cond:
            return len(self._fetch_state)

    def _onscreen_fetches_locked(self) -> bool:
        return any(st.prio < PRIO_EAGER_NEWEST for st in self._fetch_state.values())

    def onscreen_fetches_pending(self) -> bool:
        """True while the user waits for a download: the viewer, an export, or thumbnails on screen."""
        with self._dl_cond:
            return self._onscreen_fetches_locked()

    def wait_for_onscreen_fetches(self) -> None:
        """Block until no download the user waits for is queued or running, or the server stops.

        For background transfers that share the connection (uploads), so they never slow
        browsing. The download queue wakes it whenever it changes; there is no timer.
        """
        with self._dl_cond:
            while not self._stop_event.is_set() and self._onscreen_fetches_locked():
                self._dl_cond.wait()

    def _is_cancelled(self, asset_id: str, tier: str, gen: int) -> bool:
        with self._state_lock:
            st = self._fetch_state.get((asset_id, tier))
            return st is not None and (st.gen != gen or st.cancelled)

    def _wake_resolver(self) -> None:
        with self._resolve_cond:
            self._resolve_wakeup = True
            self._resolve_cond.notify_all()

    def _resolve_worker_loop(self) -> None:
        """Resolve assets for thumbnail downloads in batched records/lookup RPCs.

        Each round takes the assets download workers are waiting for, then the head
        of the thumbnail download queue in priority order, up to RESOLVE_AHEAD ahead,
        so the assets resolved fit the live-asset cache until they are downloaded and
        an on-screen request is never stuck behind a background backlog.
        """
        while True:
            with self._resolve_cond:
                # No timeout: work, sign-in and stop all notify _resolve_cond.
                while not self._stop_event.is_set() and not (
                        self._auth_ready.is_set() and (self._resolve_wakeup or self._awaiting)):
                    self._resolve_cond.wait()
                if self._stop_event.is_set():
                    break
                self._resolve_wakeup = False
                awaiting = list(self._awaiting)
            with self._dl_cond:
                head = self._queue_head_ids_locked(RESOLVE_AHEAD)

            now = time.monotonic()
            with self._state_lock:
                for aid in [a for a, ts in self._batch_resolved_miss.items() if now - ts > RESOLVE_MISS_TTL_SEC]:
                    del self._batch_resolved_miss[aid]
                misses = dict(self._batch_resolved_miss)
            awaited = set(awaiting)
            batch_ids: list[str] = []
            with self._resolve_cond:
                for aid in dict.fromkeys(awaiting + head):
                    if len(batch_ids) >= LOOKUP_BATCH_ASSETS * 2:
                        self._resolve_wakeup = True  # more to do next round
                        break
                    if aid in self._resolving_assets or (aid not in awaited and aid in misses):
                        continue
                    if self._get_cached_live_asset(aid) is not None or self._has_cached_shared_url(aid):
                        continue
                    self._resolving_assets.add(aid)
                    batch_ids.append(aid)
            if not batch_ids:
                continue

            try:
                self._resolve_batch(batch_ids, awaited)
            except Exception:
                if not self._retired:  # signed out: the catalog closed under it
                    raise
            finally:
                with self._resolve_cond:
                    for aid in batch_ids:
                        self._resolving_assets.discard(aid)
                    self._resolve_cond.notify_all()

    def _resolve_batch(self, batch_ids: list[str], awaited: set[str]) -> None:
        session = self._current_session()  # before any request
        infos = self.db.lookup_assets_zone_batch(batch_ids)
        by_zone: dict[str, list[tuple[str, str | None]]] = {}
        unresolvable: list[str] = []
        for aid in batch_ids:
            info = infos.get(aid)
            zone_name = str((info or {}).get("zone_name") or "")
            if not info or not zone_name:
                unresolvable.append(aid)
                continue
            if aid not in awaited:
                # Skip the CloudKit lookup when every tier this asset is queued for is on disk.
                with self._state_lock:
                    tiers = [t for t in ("thumb", "preview_source", "display", "original", "video") if (aid, t) in self._fetch_state]
                on_disk = bool(tiers)
                for tier in tiers:
                    cache_key, ext, _ = _cache_plan_for_info(aid, tier, info)
                    abs_path = self.cache_dir / sharded_rel_path(tier, cache_key, ext)
                    if not (abs_path.is_file() and abs_path.stat().st_size > 0):
                        on_disk = False
                        break
                if on_disk:
                    continue
            by_zone.setdefault(zone_name, []).append((aid, info.get("master_id") or None))

        now = time.monotonic()
        if by_zone:
            try:
                libs = self._ensure_libraries()
            except Exception as exc:  # the workers waiting look the assets up themselves
                if _is_refusal(exc):
                    self._report_refused(session, exc)
                else:
                    self._log(f"Batch resolve could not open the libraries: {exc}")
                return
            lib_by_zone: dict[str, Any] = {}
            for lib in libs.values():
                zid = getattr(lib, "zone_id", None)
                zname = str(zid["zoneName"]) if isinstance(zid, dict) and "zoneName" in zid else ""
                if zname:
                    lib_by_zone[zname] = lib
            for zone_name, pairs in by_zone.items():
                resolved: dict[str, Any] = {}
                if zone_name.startswith("SharedStream:"):
                    album_id = zone_name[len("SharedStream:") :]
                    resolved = self._lookup_shared_stream_assets(album_id, zone_name, [aid for aid, _ in pairs])
                else:
                    target_lib = lib_by_zone.get(zone_name)
                    if target_lib is not None:
                        try:
                            resolved = self._batch_lookup_assets(target_lib, zone_name, pairs)
                        except Exception as exc:
                            if _is_refusal(exc):  # a replaced session's: the workers look again
                                self._report_refused(session, exc)
                                return
                            self._log(f"Batch resolve failed for {zone_name}: {exc}")
                with self._state_lock:
                    for aid, _ in pairs:
                        if (
                            aid not in resolved
                            and aid not in self._live_assets
                            and aid not in self._pinned_head_assets
                            and aid not in self._shared_stream_urls
                        ):
                            self._batch_resolved_miss[aid] = now
        if unresolvable:
            with self._state_lock:
                for aid in unresolvable:
                    self._batch_resolved_miss[aid] = now

    def _cache_shared_stream_asset(self, asset_id: str, zone_name: str, asset: Any) -> None:
        """Cache lightweight CDN URLs for a Shared Stream asset (never evicted at 200 items)."""
        urls = _extract_shared_asset_urls(asset)
        service = getattr(asset, "_service", None)
        if urls and service is not None and callable(getattr(getattr(service, "session", None), "get", None)):
            with self._state_lock:
                self._shared_stream_service = service
                self._shared_stream_urls[asset_id] = urls
                self._shared_stream_urls.move_to_end(asset_id)
                while len(self._shared_stream_urls) > MAX_SHARED_STREAM_URL_CACHE:
                    self._shared_stream_urls.popitem(last=False)
                self._batch_resolved_miss.pop(asset_id, None)
        else:
            # Fallback for mocks / assets without direct HTTP download URLs.
            self._cache_live_asset(asset_id, zone_name, asset, pin=False)

    def _has_cached_shared_url(self, asset_id: str) -> bool:
        with self._state_lock:
            return asset_id in self._shared_stream_urls and self._shared_stream_service is not None

    def _get_cached_shared_urls(self, asset_id: str) -> tuple[Any, dict[str, str]] | None:
        with self._state_lock:
            urls = self._shared_stream_urls.get(asset_id)
            service = self._shared_stream_service
            if urls is None or service is None:
                return None
            self._shared_stream_urls.move_to_end(asset_id)
            return service, dict(urls)

    def _evict_shared_url(self, asset_id: str) -> None:
        with self._state_lock:
            self._shared_stream_urls.pop(asset_id, None)

    def _get_shared_album_lock(self, album_id: str) -> threading.Lock:
        with self._state_lock:
            lock = self._shared_album_locks.get(album_id)
            if lock is None:
                lock = threading.Lock()
                self._shared_album_locks[album_id] = lock
            return lock

    def _lookup_shared_stream_assets(
        self,
        album_id: str,
        zone_name: str,
        asset_ids: list[str],
        *,
        force_refresh: bool = False,
    ) -> dict[str, Any]:
        wanted = set(asset_ids)
        if not wanted:
            return {}

        # Coalesce concurrent worker resolutions for the same Shared Album so multiple
        # download threads never crawl the same webgetassets stream simultaneously.
        album_lock = self._get_shared_album_lock(album_id)
        with album_lock:
            found: dict[str, Any] = {}
            if not force_refresh:
                for aid in list(wanted):
                    cached = self._get_cached_live_asset(aid)
                    if cached is not None:
                        found[aid] = cached[1]
                        wanted.discard(aid)
                    elif self._has_cached_shared_url(aid):
                        wanted.discard(aid)
                if not wanted:
                    return found

            with self._state_lock:
                alb = self._shared_stream_albums.get(album_id)
            if alb is None:
                shared_lib = self._get_shared_stream_library()
                if shared_lib is not None:
                    try:
                        albums_container = getattr(shared_lib, "albums", None)
                        if albums_container is not None:
                            items = albums_container.values() if isinstance(albums_container, dict) else albums_container
                            with self._state_lock:
                                for candidate in items:
                                    cid = str(getattr(candidate, "id", "") or "")
                                    if cid:
                                        self._shared_stream_albums[cid] = candidate
                                alb = self._shared_stream_albums.get(album_id)
                    except Exception as exc:
                        self._log(f"Shared album lookup failed for {album_id}: {exc}")
            if alb is None:
                return found

            def _ingest_page(page_items: list[Any]) -> set[str]:
                page_unique: set[str] = set()
                for asset in page_items:
                    aid = str(getattr(asset, "asset_id", None) or getattr(asset, "id", "") or "")
                    if not aid:
                        continue
                    page_unique.add(aid)
                    self._cache_shared_stream_asset(aid, zone_name, asset)
                    if aid in wanted:
                        self._cache_live_asset(aid, zone_name, asset, pin=False)
                        found[aid] = asset
                        wanted.discard(aid)
                return page_unique

            try:
                get_at = getattr(alb, "_get_photos_at", None)
                if not callable(get_at):
                    _ingest_page(list(alb))
                    return found

                # Position-targeted windowing: query the tight webgetassets slices around
                # the requested album_assets positions (e.g. newest tail offset ~950..1022)
                # instead of crawling from offset=0 every time.
                positions = self.db.lookup_shared_album_positions(album_id, wanted)
                window_span = SHARED_STREAM_RESOLVE_WINDOW * 2
                if positions:
                    sorted_pos = sorted(set(positions.values()))
                    windows: list[int] = []
                    for pos in sorted_pos:
                        if not windows or pos >= windows[-1] + window_span:
                            windows.append(max(0, pos - 10))
                    for start_offset in windows:
                        if not wanted or self._stop_event.is_set():
                            break
                        page = list(get_at(start_offset, DirectionEnum.ASCENDING, SHARED_STREAM_RESOLVE_WINDOW))
                        if page:
                            _ingest_page(page)

                # Fallback scan only if some wanted assets shifted out of their stored positions.
                if wanted and not self._stop_event.is_set():
                    offset = 0
                    seen_scan: set[str] = set()
                    while wanted and not self._stop_event.is_set():
                        page = list(get_at(offset, DirectionEnum.ASCENDING, SHARED_STREAM_CRAWL_PAGE_SIZE))
                        if not page:
                            break
                        page_unique = _ingest_page(page)
                        new_in_scan = len(page_unique - seen_scan)
                        seen_scan.update(page_unique)
                        if new_in_scan == 0:
                            break
                        offset += len(page_unique)
            except Exception as exc:
                self._log(f"Shared stream asset resolution failed ({album_id}): {exc}")
            return found

    def _download_worker_loop(self, *, viewer_only: bool = False) -> None:
        while True:
            item: tuple[str, str, int] | None = None
            with self._dl_cond:
                # No timeout: a queued fetch, a finished download, sign-in and stop all
                # notify _dl_cond.
                while not self._stop_event.is_set():
                    if self._auth_ready.is_set():
                        item = self._pop_fetch_locked(viewer_only=viewer_only)
                        if item is not None:
                            break
                    self._dl_cond.wait()
            if item is None:
                return  # stopped
            aid, tier, gen = item
            if not viewer_only:
                self._wake_resolver()  # the queue head moved
            self._download_one(aid, tier, gen)

    def _lookup_live_asset(
        self,
        asset_id: str,
        force_refresh: bool = False,
        *,
        wait_for_batch: bool = True,
        tier: str = "thumb",
        gen: int = 0,
    ) -> tuple[str, Any] | None:
        if not force_refresh:
            found = self._get_cached_live_asset(asset_id)
            if found is not None:
                return found

            # Thumbnail workers coalesce on the batch resolver; viewer/export workers
            # bypass it (wait_for_batch=False) so opening a photo/video never stalls.
            if wait_for_batch:
                asked = time.monotonic()
                with self._state_lock:
                    miss_ts = self._batch_resolved_miss.get(asset_id, 0.0)
                if miss_ts and asked - miss_ts < RESOLVE_MISS_TTL_SEC:
                    return None
                with self._resolve_cond:
                    self._awaiting.add(asset_id)
                    self._resolve_wakeup = True
                    self._resolve_cond.notify_all()
                    try:
                        while (
                            not self._stop_event.is_set()
                            and time.monotonic() - asked < RESOLVE_WAIT_SEC
                            and not (gen > 0 and self._is_cancelled(asset_id, tier, gen))
                        ):
                            if self._get_cached_live_asset(asset_id) is not None or self._has_cached_shared_url(asset_id):
                                break
                            with self._state_lock:
                                if self._batch_resolved_miss.get(asset_id, 0.0) >= asked:
                                    return None
                            self._resolve_cond.wait(timeout=0.2)
                    finally:
                        self._awaiting.discard(asset_id)
                if gen > 0 and self._is_cancelled(asset_id, tier, gen):
                    return None
                found = self._get_cached_live_asset(asset_id)
                if found is not None:
                    return found

        info = self.db.lookup_asset_zone(asset_id)
        if not info:
            return None
        zone_name = str(info.get("zone_name") or "")
        master_id = str(info.get("master_id") or "") or None
        if not zone_name:
            return None

        if zone_name.startswith("SharedStream:"):
            album_id = zone_name[len("SharedStream:") :]
            resolved = self._lookup_shared_stream_assets(
                album_id, zone_name, [asset_id], force_refresh=force_refresh
            )
            fresh = resolved.get(asset_id)
            if fresh is not None:
                return (zone_name, fresh)
            return None

        target_lib = self._find_library_for_zone(zone_name)
        if target_lib is None:
            return None

        resolved = self._batch_lookup_assets(target_lib, zone_name, [(asset_id, master_id)])
        fresh = resolved.get(asset_id)
        if fresh is not None:
            return (zone_name, fresh)
        return None

    def _download_one(self, asset_id: str, tier: str, gen: int = 0) -> None:
        key = (asset_id, tier)
        source_id = "icloud"
        session = self._current_session()  # before any request
        try:
            if self._stop_event.is_set() or (gen > 0 and self._is_cancelled(asset_id, tier, gen)):
                return

            info = self.db.lookup_asset_zone(asset_id) or {}
            source_id = str(info.get("source_id") or "icloud")
            cache_key, ext, candidate_versions = _cache_plan_for_info(asset_id, tier, info)

            rel_path = sharded_rel_path(tier, cache_key, ext)
            abs_path = self.cache_dir / rel_path
            if abs_path.is_file() and abs_path.stat().st_size > 0:
                self.db.record_cache_entry(cache_key, tier, rel_path, abs_path.stat().st_size)
                self._emit({
                    "event": "asset_ready",
                    "source_id": source_id,
                    "asset_id": asset_id,
                    "tier": tier,
                    "cache_key": cache_key,
                    "rel_path": rel_path,
                })
                return

            written_bytes = self._download_to_path_with_retry(
                asset_id,
                candidate_versions,
                target=abs_path,
                tier=tier,
                gen=gen,
            )
            if self._stop_event.is_set() or (gen > 0 and self._is_cancelled(asset_id, tier, gen)):
                return
            if not written_bytes:
                self._emit({
                    "event": "asset_failed",
                    "source_id": source_id,
                    "asset_id": asset_id,
                    "tier": tier,
                    "reason": "Download returned no data",
                })
                return

            self.db.record_cache_entry(cache_key, tier, rel_path, written_bytes)
            self._emit({
                "event": "asset_ready",
                "source_id": source_id,
                "asset_id": asset_id,
                "tier": tier,
                "cache_key": cache_key,
                "rel_path": rel_path,
            })
        except _VideoInImageTierError as exc:
            self._log(f"Blocked video payload in image tier ({tier} {asset_id}): {exc}")
            self._emit({
                "event": "asset_failed",
                "source_id": source_id,
                "asset_id": asset_id,
                "tier": tier,
                "reason": str(exc),
            })
        except Exception as exc:
            self._log(f"Download failed ({tier} {asset_id}): {exc}")
            if _is_refusal(exc) and not self._report_refused(session, exc) and self._requeue_fetch(key, gen):
                return  # a replaced session's refusal: download it again under the newer one
            self._emit({
                "event": "asset_failed",
                "source_id": source_id,
                "asset_id": asset_id,
                "tier": tier,
                "reason": redact_text(_sync_error_text(exc, retried=False)),
            })
        finally:
            with self._dl_cond:
                st = self._fetch_state.get(key)
                if st is not None and st.active and st.gen == gen:
                    self._dl_active[asset_id] -= 1
                    if self._dl_active[asset_id] <= 0:
                        del self._dl_active[asset_id]
                    if st.requeue_prio is not None and not self._stop_event.is_set():
                        st.active = False
                        st.cancelled = False
                        st.prio = st.requeue_prio
                        st.requeue_prio = None
                        st.gen = next(self._dl_gen)
                        heapq.heappush(self._heap_for_tier(tier), (st.prio, 0, next(self._dl_seq), asset_id, tier, st.gen))
                        self._dl_cond.notify_all()
                    else:
                        del self._fetch_state[key]
                    self._dl_cond.notify_all()

    def _requeue_fetch(self, key: tuple[str, str], gen: int) -> bool:
        """Have the running download ``key`` queued again once it ends; False if it was cancelled.

        The workers take it when a session is usable: at once under a newer open session, or
        after the sign-in under way opens one.
        """
        with self._dl_cond:
            st = self._fetch_state.get(key)
            if st is None or not st.active or st.gen != gen or (st.cancelled and st.requeue_prio is None):
                return False
            if st.requeue_prio is None:
                st.requeue_prio = st.prio
            return True

    def _open_url_download_service(self, service: Any, url: str) -> Any:
        session = getattr(service, "session", None)
        if session is not None and callable(getattr(session, "request_raw", None)):
            # Not get(): it raises on 401/403/410 as if iCloud had rejected the session.
            resp = _request_validated_asset(session, url, timeout=(15, 120))
            status = getattr(resp, "status_code", 200)
            if isinstance(status, int) and status in (401, 403, 410):
                close_fn = getattr(resp, "close", None)
                if callable(close_fn):
                    close_fn()
                # Apple's signed CDN URLs return 401/403/410 when expired; retry via
                # CloudKit records/lookup instead of tearing down the iCloud session.
                raise _ExpiredAssetUrlError(f"HTTP {status} expired CDN URL")
            if isinstance(status, int) and status >= 400:
                close_fn = getattr(resp, "close", None)
                if callable(close_fn):
                    close_fn()
                raise _AssetHttpError(status)
            return resp
        return None

    def _open_url_download(self, asset: Any, url: str) -> Any:
        return self._open_url_download_service(getattr(asset, "_service", None), url)

    def _open_asset_download(self, asset: Any, version: str) -> Any:
        """Open a streaming response when possible, falling back to asset.download(version)."""
        dl_url_fn = getattr(asset, "download_url", None)
        if callable(dl_url_fn):
            url = dl_url_fn(version)
            if url:
                resp = self._open_url_download(asset, url)
                if resp is not None:
                    return resp
        return asset.download(version)

    def _adjusted_video_urls(self, asset: Any) -> list[tuple[str, str]]:
        """Return rendered video URLs from CPLAsset (e.g. edited/slo-mo videos and Live Photos)."""
        asset_rec = getattr(asset, "asset_record", None)
        if not asset_rec:
            return []
        is_video = _normalize_item_type(getattr(asset, "item_type", "image")) == "video"
        fields = (
            ("resVidMedRes", "resVidFullRes", "resVidSmallRes")
            if is_video
            else ("resVidComplRes", "resVidMedRes", "resVidSmallRes")
        )
        urls: list[tuple[str, str]] = []
        for field in fields:
            url = _extract_record_download_url(asset_rec, field)
            if url:
                urls.append((field, url))
        return urls

    def _stream_response_to_file(
        self,
        resp: Any,
        *,
        target: Path,
        asset_id: str,
        tier: str,
        gen: int,
    ) -> int:
        """Stream response chunks into a temp file and atomically replace target."""
        guard_video = tier in ("thumb", "preview_source", "display")
        emit_progress = tier == "video"
        expected_total = 0
        if emit_progress:
            headers = getattr(resp, "headers", None)
            if headers is not None and hasattr(headers, "get"):
                try:
                    expected_total = max(0, int(headers.get("content-length") or 0))
                except (TypeError, ValueError):
                    expected_total = 0
        last_progress_mono = 0.0
        target.parent.mkdir(parents=True, exist_ok=True)
        fd, tmp_name = tempfile.mkstemp(prefix=".chitra_", dir=str(target.parent))
        total_bytes = 0
        replaced = False
        try:
            with os.fdopen(fd, "wb") as handle:
                iter_content = getattr(resp, "iter_content", None)
                if callable(iter_content):
                    header_buf = bytearray()
                    header_checked = False
                    for chunk in iter_content(STREAM_CHUNK_BYTES):
                        if not chunk:
                            continue
                        if self._stop_event.is_set() or (gen > 0 and self._is_cancelled(asset_id, tier, gen)):
                            return 0
                        if guard_video and not header_checked:
                            header_buf.extend(chunk[: max(0, 12 - len(header_buf))])
                            if len(header_buf) >= 12:
                                header_checked = True
                                if _is_video_ftyp_header(bytes(header_buf[:12])):
                                    raise _VideoInImageTierError(
                                        "Refused to cache video container in image tier"
                                    )
                        handle.write(chunk)
                        total_bytes += len(chunk)
                        if emit_progress:
                            now_mono = time.monotonic()
                            if now_mono - last_progress_mono >= ASSET_PROGRESS_MIN_INTERVAL_SEC:
                                last_progress_mono = now_mono
                                self._emit({
                                    "event": "asset_progress",
                                    "asset_id": asset_id,
                                    "tier": tier,
                                    "received": total_bytes,
                                    "total": expected_total,
                                })
                else:
                    raw = resp.content if hasattr(resp, "content") else bytes(resp)
                    if not raw:
                        return 0
                    if guard_video and _is_video_ftyp_header(raw[:12]):
                        raise _VideoInImageTierError("Refused to cache video container in image tier")
                    handle.write(raw)
                    total_bytes = len(raw)

                if total_bytes <= 0 or self._stop_event.is_set() or (gen > 0 and self._is_cancelled(asset_id, tier, gen)):
                    return 0
                handle.flush()
                os.fsync(handle.fileno())

            os.replace(tmp_name, target)
            replaced = True
            return total_bytes
        finally:
            if not replaced:
                try:
                    os.unlink(tmp_name)
                except OSError:
                    pass
            close_fn = getattr(resp, "close", None)
            if callable(close_fn):
                try:
                    close_fn()
                except Exception:
                    pass

    def _try_download_cached_shared_url(
        self,
        asset_id: str,
        candidate_versions: tuple[str, ...],
        *,
        target: Path,
        tier: str,
        gen: int,
    ) -> tuple[int, bool]:
        """Attempt streaming directly from cached Shared Stream CDN URLs.

        Returns ``(bytes_written, should_retry)``. If ``bytes_written > 0`` the download
        succeeded. If ``should_retry`` is True, the cached URL expired or failed transiently
        and was evicted so the caller should retry via a fresh lookup.
        """
        cached_shared = self._get_cached_shared_urls(asset_id)
        if cached_shared is None:
            return 0, False
        svc, url_map = cached_shared
        avail_urls = [v for v in candidate_versions if v in url_map]
        if not avail_urls:
            return 0, False
        chosen = avail_urls[0]
        try:
            resp = self._open_url_download_service(svc, url_map[chosen])
            if resp is not None:
                written = self._stream_response_to_file(
                    resp,
                    target=target,
                    asset_id=asset_id,
                    tier=tier,
                    gen=gen,
                )
                if written > 0:
                    return written, False
        except _VideoInImageTierError:
            raise
        except _ExpiredAssetUrlError as exc:
            self._log(f"Shared URL expired on attempt 1 ({asset_id}/{chosen}): {exc}")
            self._evict_shared_url(asset_id)
            return 0, True
        except Exception as exc:
            self._log(f"Shared URL download failed ({asset_id}/{chosen}): {exc}")
            if _is_auth_error(exc):
                raise
            self._evict_shared_url(asset_id)
            return 0, True
        return 0, False

    def _download_to_path_with_retry(
        self,
        asset_id: str,
        candidate_versions: tuple[str, ...],
        *,
        target: Path,
        tier: str,
        gen: int,
    ) -> int:
        for attempt in range(2):
            # Fast path for Shared Album assets whose CDN URLs are already cached in memory
            # (populated during sync or a previous position-window resolution): stream directly
            # without touching _live_assets or webgetassets. On 401/403/410 expiry, evict and
            # fall through to attempt 1 (force_refresh=True).
            if attempt == 0:
                written, should_retry = self._try_download_cached_shared_url(
                    asset_id, candidate_versions, target=target, tier=tier, gen=gen
                )
                if written > 0:
                    return written
                if self._stop_event.is_set() or (gen > 0 and self._is_cancelled(asset_id, tier, gen)):
                    return 0
                if should_retry:
                    continue

            found = self._lookup_live_asset(
                asset_id,
                force_refresh=(attempt == 1),
                wait_for_batch=(tier == "thumb"),
                tier=tier,
                gen=gen,
            )
            if found is None:
                # A batch resolver call may have populated _shared_stream_urls while we waited.
                if attempt == 0:
                    written, should_retry = self._try_download_cached_shared_url(
                        asset_id, candidate_versions, target=target, tier=tier, gen=gen
                    )
                    if written > 0:
                        return written
                    if should_retry:
                        continue
                return 0
            _, asset = found

            # For rendered/adjusted videos (including slo-mo and trimmed clips), prefer
            # CPLAsset's rendered video derivatives before falling back to CPLMaster.
            if tier == "video":
                expired_adj = False
                for field_name, url in self._adjusted_video_urls(asset):
                    try:
                        resp = self._open_url_download(asset, url)
                        if resp is None:
                            continue
                        written = self._stream_response_to_file(
                            resp,
                            target=target,
                            asset_id=asset_id,
                            tier=tier,
                            gen=gen,
                        )
                        if written > 0:
                            return written
                        if self._stop_event.is_set() or (gen > 0 and self._is_cancelled(asset_id, tier, gen)):
                            return 0
                    except _ExpiredAssetUrlError as exc:
                        self._log(
                            f"Adjusted video URL expired on attempt {attempt + 1} ({asset_id}/{field_name}): {exc}"
                        )
                        expired_adj = True
                        if attempt == 0:
                            break
                    except Exception as exc:
                        self._log(
                            f"Adjusted video download attempt {attempt + 1} failed ({asset_id}/{field_name}): {exc}"
                        )
                        if _is_auth_error(exc):
                            raise
                if expired_adj and attempt == 0:
                    continue

            versions = getattr(asset, "versions", {}) or {}
            available = [v for v in candidate_versions if v in versions]
            if not available:
                return 0
            # On attempt 0 try only the preferred version so an expired signed URL
            # triggers a fresh CloudKit records/lookup instead of falling back to a
            # secondary/larger version. On attempt 1 (fresh URLs), try fallbacks too.
            to_try = available[:1] if attempt == 0 else available
            for chosen in to_try:
                try:
                    resp = self._open_asset_download(asset, chosen)
                    if resp is None:
                        continue
                    written = self._stream_response_to_file(
                        resp,
                        target=target,
                        asset_id=asset_id,
                        tier=tier,
                        gen=gen,
                    )
                    if written > 0:
                        return written
                    if self._stop_event.is_set() or (gen > 0 and self._is_cancelled(asset_id, tier, gen)):
                        return 0
                except _VideoInImageTierError:
                    raise
                except _ExpiredAssetUrlError as exc:
                    self._log(f"Asset URL expired on attempt {attempt + 1} ({asset_id}/{chosen}): {exc}")
                except Exception as exc:
                    self._log(f"Asset download attempt {attempt + 1} failed ({asset_id}/{chosen}): {exc}")
                    if _is_auth_error(exc):
                        raise
            if attempt == 0:
                continue
            return 0
        return 0
