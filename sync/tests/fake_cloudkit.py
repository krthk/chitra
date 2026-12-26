"""Deterministic fake CloudKit Photos zone for sidecar scale tests (F0.8b).

Replaces pyicloud at the CloudKit boundary: the production ``SyncServer`` code
paths (newest-first crawl via ``_get_photos_at``, ``changes/zone`` pages, batched
``records/lookup`` + ``_process_photo_list_response`` and ``asset.download``)
run unchanged against it. Nothing here touches the network.

The remote zone is a list of integer keys, newest first. Key ``k`` is asset
``<prefix>A<k>`` with master ``<prefix>M<k>``, captured at ``T0 + k * step``,
so a larger key is newer. Assets are built on demand from their key, so a
300k-asset zone costs a few MB in the test process, not the size of 300k
pyicloud objects.

Every remote mutation appends to a change log; a sync token is a position in
that log (``tok-<zone>-<n>``), and the client's ``iter_changes(zone_req=...)``
replays it in ``changes/zone`` pages of pyicloud's own models, each with the token
of its end. A deletion without a type is a ``CKTombstoneRecord``. The Personal
Library's stand-ins of Shared Library photos (``touch_stand_ins``) carry
``isSparsePrivateRecord`` (#793).

User albums are CPLAlbum records and one CPLContainerRelation per member, named
``<asset>-IN-<album>``. Assumed, not checked against a live account: a photo joining or
leaving an album logs only its relation and leaves the album's ``recordChangeTag`` alone,
an album's listing leaves deleted and hidden photos out, and deleting or restoring a photo
logs nothing about its albums.

People are CPLPerson and CPLFaceCrop records, kept as the JSON iCloud sends (the shapes come
from a read-only probe) and parsed by pyicloud's own models. As there, only ``changes/zone``
serves them (``desiredRecordTypes``), a page can hold none of them though more is coming, and
a query for them fails. The filtered feed also reports every deletion in the zone, of
whatever type, and ``records/lookup`` returns a face crop by name (both seen live).

The faces confirmed in a photo are bytes in its CPLAsset record (``set_faces``), which the filtered
feed serves too; a photo is in it once something about it changed, as in the photo delta.
"""

from __future__ import annotations

import base64
import datetime as dt
import io
import plistlib
import random
import struct
import threading
import time
from array import array
from types import SimpleNamespace
from typing import Any, Callable, Iterator

import requests
from pyicloud.common.cloudkit.models import CKRecord, CKTombstoneRecord, CKZoneChangesZone
from pyicloud.services.photos.exceptions import PhotosApiError
from pyicloud.session import PyiCloudSession
from requests.adapters import BaseAdapter

T0 = dt.datetime(2015, 1, 1, tzinfo=dt.timezone.utc)
CHANGES_PAGE = 200
# A CPLAsset record's faces with one face of a person (020): field 2, holding the person's
# record name (field 1) and the centre (2 and 3).
FACE_OF_PERSON = b"\x12\x1a\x0a\x06person" + b"\x11" + struct.pack("<d", 0.5) + b"\x19" + struct.pack("<d", 0.5)


class Fault(Exception):
    """Raised by fault hooks to simulate a network failure at a chosen point."""


class FakeTransport(BaseAdapter):
    """Answers requests in order from (status, body) pairs, or with what a function returns
    for each request; an exception is raised instead. A third item adds response headers."""

    def __init__(self, *answers: Any) -> None:
        super().__init__()
        pending = list(answers)
        self.answer = answers[0] if callable(answers[0]) else lambda _request: pending.pop(0)
        self.requests: list[requests.PreparedRequest] = []
        self.responses: list[requests.Response] = []

    def send(self, request: requests.PreparedRequest, **kwargs: Any) -> requests.Response:
        del kwargs
        self.requests.append(request)
        answer = self.answer(request)
        if isinstance(answer, Exception):
            raise answer
        resp = requests.Response()
        resp.status_code, body, *headers = answer
        resp.headers.update(*headers)
        resp.raw = io.BytesIO(body)
        resp.headers["Content-Length"] = str(len(body))
        resp.url = request.url or ""
        resp.request = request
        self.responses.append(resp)
        return resp

    def close(self) -> None:
        pass


def real_session(cookie_dir: str, transport: FakeTransport) -> PyiCloudSession:
    """pyicloud's own session class; only the network below it is fake."""
    service: Any = SimpleNamespace(account_name="fake@example.com", requires_2sa=False)
    session = PyiCloudSession(service, "client", cookie_dir, verify=True)
    session.mount("https://", transport)
    return session


class _Fields:
    __slots__ = ("_data",)

    def __init__(self, data: dict[str, Any]) -> None:
        self._data = data

    def get_value(self, key: str) -> Any:
        return self._data.get(key)


class FakeRecord:
    __slots__ = ("recordName", "recordType", "fields")

    def __init__(
        self, record_name: str, record_type: str, master_ref: str | None = None, extra: dict[str, Any] | None = None
    ) -> None:
        self.recordName = record_name
        self.recordType = record_type
        data: dict[str, Any] = {"masterRef": SimpleNamespace(recordName=master_ref)} if master_ref else {}
        data.update(extra or {})
        self.fields = _Fields(data)


class FakeAsset:
    """Enough of pyicloud's PhotoAsset for ``_asset_to_row`` and the download path."""

    __slots__ = (
        "asset_id", "id", "master_id", "filename", "item_type", "is_live_photo", "created",
        "added_date", "dimensions", "asset_record", "master_record", "versions", "_zone",
    )

    def __init__(self, zone: "FakeZone", key: int) -> None:
        self._zone = zone
        name = zone.asset_name(key)
        self.asset_id = name
        self.id = name
        self.master_id = zone.master_name(zone.master_key(key))
        video = zone.is_video(key)
        self.item_type = "movie" if video else "image"
        self.filename = f"IMG_{key:07d}.{'MOV' if video else 'GIF' if zone.is_gif(key) else 'HEIC'}"
        self.is_live_photo = zone.is_live_photo(key)
        self.created = zone.created_at(key)
        self.added_date = self.created
        self.dimensions = (4032, 3024) if key % 4 else (3024, 4032)
        over = zone.overrides.get(key, {})
        self.asset_record = {
            "fields": {
                "assetDate": {"value": int(self.created.timestamp() * 1000)},
                "timeZoneOffset": {"value": 3600 * ((key % 5) - 2)},
                "isFavorite": {"value": int(over.get("favorite", key % 17 == 0))},
                "isHidden": {"value": int(over.get("hidden", False))},
                "isDeleted": {"value": int(over.get("deleted", False))},
            }
        }
        if "expunge_ms" in over:
            self.asset_record["fields"]["dateExpunged"] = {"value": over["expunge_ms"]}
        if video:
            self.asset_record["fields"]["duration"] = {"value": round(zone.video_duration_sec(key) * 1000)}
        for field, value in (zone.subtype_fields(key) | zone.asset_details.get(key, {})).items():
            self.asset_record["fields"][field] = {"value": value}
        self.master_record = {"fields": {"itemType": {"value": zone.master_item_type(key)}}}
        for field, value in zone.master_details.get(zone.master_key(key), {}).items():
            self.master_record["fields"][field] = {"value": value}
        rev = over.get("rev", 0)
        if video:
            self.versions = {
                "thumb": {"checksum": f"vthumb{key}"},
                "thumb_image": {"checksum": f"pthumb{key}.{rev}"},
                "medium_image": {"checksum": f"pmed{key}.{rev}"},
                "original": {"checksum": f"orig{key}"},
            }
        else:
            self.versions = {
                "thumb": {"checksum": f"thumb{key}.{rev}"},
                "medium": {"checksum": f"med{key}.{rev}"},
                "original": {"checksum": f"orig{key}"},
            }

    def download(self, version: str = "original") -> bytes:
        return self._zone.download(self, version)


class _FakeClient:
    def __init__(self, zone: "FakeZone") -> None:
        self._zone = zone

    def lookup(self, *, record_names: list[str], zone_id: Any, desired_keys: Any = None) -> Any:
        del zone_id
        zone = self._zone
        zone.rpc("lookup", len(record_names))
        records: list[FakeRecord] = []
        for rn in record_names:
            if rn in zone.albums:
                records.append(FakeRecord(rn, "CPLAlbum"))
                continue
            if rn in zone.deleted_albums:
                records.append(CKTombstoneRecord(recordName=rn, deleted=True))
                continue
            if rn in zone.people:
                records.append(CKRecord.model_validate(zone.person_record(rn, desired_keys)))
                continue
            key = zone.key_for_name(rn)
            if key is None or not zone.exists(key):
                continue
            if rn in zone.record_errors:
                records.append(SimpleNamespace(recordName=rn, serverErrorCode=zone.record_errors[rn]))
                continue
            if rn in zone.lookup_missing:
                continue
            if rn in zone.lookup_tombstones:
                records.append(CKTombstoneRecord(recordName=rn, deleted=True))
                continue
            if rn == zone.asset_name(key):
                extra = {"duration": round(zone.video_duration_sec(key) * 1000)} if zone.is_video(key) else {}
                extra.update(zone.subtype_fields(key) | zone.asset_details.get(key, {}))
                rtype, master_ref = "CPLAsset", zone.master_name(zone.master_key(key))
            else:
                extra = {"itemType": zone.master_item_type(key)} | zone.master_details.get(key, {})
                rtype, master_ref = "CPLMaster", None
            if desired_keys is not None:  # CloudKit then returns no other field
                extra = {k: v for k, v in extra.items() if k in desired_keys}
                master_ref = master_ref if "masterRef" in desired_keys else None
            records.append(FakeRecord(rn, rtype, master_ref=master_ref, extra=extra))
        return SimpleNamespace(records=records)

    def query(self, *, query: Any, **_: Any) -> Any:
        """Only for people, which no index lists."""
        raise PhotosApiError(f"no such index: {query.recordType}", status=400)

    def iter_changes(self, *, zone_req: Any) -> Iterator[CKZoneChangesZone]:
        """changes/zone. Unfiltered, the photos' delta: the log as it is, a record each time it
        changed. Filtered (``desiredRecordTypes``), for the people or for the photos' faces."""
        zone = self._zone
        token = zone_req.syncToken
        if zone_req.desiredRecordTypes is None:
            yield from self._photo_changes(token)
            return
        faces = "CPLAsset" in zone_req.desiredRecordTypes
        last: dict[str, int] = {}  # where each record last changed
        logged = -1  # the length of the log when ``last`` was made
        while True:
            (zone.faces_requests if faces else zone.people_requests).append(token)
            zone.rpc("faces" if faces else "people", 0)
            pos = zone.token_pos(token)
            if pos is None:
                raise _stale_token()
            with zone.lock:
                end = min(len(zone.changes), pos + zone.changes_page)
                records = []
                if logged != len(zone.changes):  # not once a record: there are 300k in the scale tests
                    last = {change[0]: i for i, change in enumerate(zone.changes)}
                    logged = len(zone.changes)
                for i in range(pos, end):
                    name, rtype, deleted = zone.changes[i]
                    if last[name] != i:
                        continue  # a record comes once, where it last changed
                    if deleted:
                        records.append({"recordName": name, "deleted": True})
                    elif rtype in zone_req.desiredRecordTypes:
                        records.append(zone.faces_record(name, zone_req.desiredKeys) if faces
                                       else zone.person_record(name, zone_req.desiredKeys))
                more = end < len(zone.changes)
            token = zone.token(end)
            yield CKZoneChangesZone.model_validate({
                "zoneID": {"zoneName": zone.name}, "syncToken": token, "moreComing": more, "records": records})
            if not more:
                return

    def _photo_changes(self, token: str | None) -> Iterator[CKZoneChangesZone]:
        zone = self._zone
        while True:
            zone.rpc("changes", 0)
            pos = zone.token_pos(token)
            if pos is None:
                raise _stale_token()
            with zone.lock:
                end = min(len(zone.changes), pos + zone.changes_page)
                records = [{"recordName": name, "deleted": True} if rtype is None else {
                    "recordName": name, "recordType": rtype, "deleted": deleted,
                    "fields": {"isSparsePrivateRecord": {"type": "INT64", "value": 1}}
                    if rtype == "CPLAsset" and name in zone.stand_ins else {}}
                    for name, rtype, deleted in zone.changes[pos:end]]
                more = end < len(zone.changes)
            token = zone.token(end)
            yield CKZoneChangesZone.model_validate({
                "zoneID": {"zoneName": zone.name}, "syncToken": token, "moreComing": more, "records": records})
            if not more:
                return


def _stale_token() -> PhotosApiError:
    return PhotosApiError("Zone changes failed: BAD_REQUEST (sync token)", status=400)


class FakeAlbum:
    """The ``lib.all`` smart album: newest first, hidden and deleted excluded."""

    def __init__(self, zone: "FakeZone") -> None:
        self._zone = zone
        self._client = _FakeClient(zone)

    def __len__(self) -> int:
        return len(self._zone.live)

    def _get_photos_at(self, offset: int, direction: Any, page_size: int) -> Iterator[FakeAsset]:
        del direction
        zone = self._zone
        zone.rpc("query", page_size, offset=offset)
        with zone.lock:
            keys = list(zone.live[offset : offset + page_size])
        for key in keys:
            yield FakeAsset(zone, key)

    @property
    def photos(self) -> Iterator[FakeAsset]:
        for key in list(self._zone.live):
            yield FakeAsset(self._zone, key)

    def _process_photo_list_response(self, records: list[Any]) -> Iterator[FakeAsset]:
        zone = self._zone
        masters: set[str] = set()
        assets_by_master: dict[str, list[str]] = {}
        for rec in records:
            if rec.recordType == "CPLAsset":
                mref = rec.fields.get_value("masterRef")
                assets_by_master.setdefault(getattr(mref, "recordName", ""), []).append(rec.recordName)
            elif rec.recordType == "CPLMaster":
                masters.add(rec.recordName)
        for mname in masters:
            for aname in assets_by_master.get(mname, ()):
                key = zone.key_for_name(aname)
                if key is not None:
                    yield FakeAsset(zone, key)


class FakeDeletedAlbum:
    """The Recently Deleted smart album: soft-deleted assets, in the order they were deleted."""

    def __init__(self, zone: "FakeZone") -> None:
        self._zone = zone

    def _get_photos_at(self, offset: int, direction: Any, page_size: int) -> Iterator[FakeAsset]:
        del direction
        zone = self._zone
        zone.rpc("deleted_query", page_size, offset=offset)
        with zone.lock:
            start = 0 if zone.deleted_index_ignores_rank else offset
            keys = zone.trashed[start : start + page_size]
        for key in keys:
            asset = FakeAsset(zone, key)
            if key in zone.deleted_index_behind:
                asset.asset_record["fields"]["isDeleted"] = {"value": 1}
            yield asset


class FakeUserAlbum:
    """What pyicloud makes of a CPLAlbum record: lists the live members, oldest first."""

    def __init__(self, zone: "FakeZone", album_id: str) -> None:
        self._zone = zone
        self.id = album_id

    def _get_photos_at(self, offset: int, direction: Any, page_size: int) -> Iterator[FakeAsset]:
        del direction
        zone = self._zone
        zone.member_requests.append((self.id, offset))
        zone.rpc("members", page_size, offset=offset)
        if self.id in zone.failing_albums:
            raise Fault(f"album {self.id}")
        with zone.lock:
            keys = zone.visible_members(self.id)[offset : offset + page_size]
        for key in keys:
            yield FakeAsset(zone, key)


class FakeLibrary:
    def __init__(self, zone: "FakeZone") -> None:
        self.zone = zone
        self.zone_id = {"zoneName": zone.name}
        self.current_sync_token = zone.token()
        self.all = FakeAlbum(zone)
        self.recently_deleted = FakeDeletedAlbum(zone)
        self.service = SimpleNamespace(session=SimpleNamespace(request_raw=zone.face_crop_request))

    def _fetch_album_records(self) -> list[dict[str, Any]]:
        self.zone.rpc("albums", 0)
        with self.zone.lock:
            return [{"recordName": album_id, "recordType": "CPLAlbum", "recordChangeTag": f"tag{album['rev']}",
                     "fields": {"albumNameEnc": {"value": base64.b64encode(album["title"].encode()).decode()},
                                "albumType": {"value": 0}, "position": {"value": position}}}
                    for position, (album_id, album) in enumerate(self.zone.albums.items())]

    def _convert_record_to_album(self, record: dict[str, Any]) -> FakeUserAlbum:
        return FakeUserAlbum(self.zone, record["recordName"])


class FakeZone:
    """The remote state of one CloudKit zone plus fault and latency hooks."""

    def __init__(
        self,
        name: str = "PrimarySync",
        count: int = 0,
        *,
        prefix: str = "",
        step_sec: int = 600,
        video_every: int = 12,
        rpc_latency: float = 0.0,
        download_latency: float = 0.0,
        changes_page: int = CHANGES_PAGE,
    ) -> None:
        self.name = name
        self.prefix = prefix
        self.step_sec = step_sec
        self.video_every = video_every
        self.rpc_latency = rpc_latency
        self.download_latency = download_latency
        self.changes_page = changes_page
        self.lock = threading.RLock()
        self.next_key = count
        self.live = array("q", range(count - 1, -1, -1))  # newest first
        self.gone: set[int] = set()  # permanently removed (tombstoned)
        self.trashed: list[int] = []  # in Recently Deleted, oldest deletion first
        self.overrides: dict[int, dict[str, Any]] = {}
        self.changes: list[tuple[str, str | None, bool]] = []
        self.rpc_counts: dict[str, int] = {"query": 0, "lookup": 0, "changes": 0}
        self.lookup_names = 0
        self.downloads: list[tuple[str, str]] = []
        self.fault_hook: Callable[[str, int], None] | None = None
        self.deleted_index_behind: set[int] = set()  # still listed, as deleted, after a restore
        self.deleted_index_ignores_rank = False  # a Recently Deleted index that answers every page alike
        # recordName -> serverErrorCode: lookups return an error entry for these instead.
        self.record_errors: dict[str, str] = {}
        self.lookup_tombstones: set[str] = set()  # recordNames lookups answer with a tombstone, no error code
        self.lookup_missing: set[str] = set()  # and those they leave out
        self.download_hook: Callable[[FakeAsset, str], None] | None = None
        # By key: more fields of the CPLAsset and CPLMaster records (asset_details, 017).
        self.asset_details: dict[int, dict[str, Any]] = {}
        self.master_details: dict[int, dict[str, Any]] = {}
        self.albums: dict[str, dict[str, Any]] = {}  # id -> title, rev (of the record), members (keys)
        self.deleted_albums: set[str] = set()
        self.failing_albums: set[str] = set()  # listing their members fails
        self.member_requests: list[tuple[str, int]] = []  # (album, offset), before any fault
        self.people: dict[str, dict[str, Any]] = {}  # CPLPerson and CPLFaceCrop records, by name
        self.people_requests: list[str | None] = []  # the token of each people request, before any fault
        self.faces: dict[str, bytes] = {}  # by record name: the CPLAsset record's faces
        self.faces_requests: list[str | None] = []  # as people_requests
        self.crop_urls = 0  # numbers the download URLs, of which each reply has new ones
        self.crop_urls_expired_up_to = 0
        self.crop_status: dict[str, int] = {}  # crop -> the HTTP error its file answers with
        self.crop_requests: list[str] = []  # crops whose file was asked for
        self.shared_masters: dict[int, int] = {}  # a duplicated photo's key -> the key whose master it uses
        # CPLAsset records here that stand in for a Shared Library photo (isSparsePrivateRecord), or
        # did before they were purged: the delta replays their changes from before.
        self.stand_ins: set[str] = set()

    # --- identity -------------------------------------------------------
    def asset_name(self, key: int) -> str:
        return f"{self.prefix}A{key:07d}"

    def master_name(self, key: int) -> str:
        return f"{self.prefix}M{key:07d}"

    def master_key(self, key: int) -> int:
        return self.shared_masters.get(key, key)

    def key_for_name(self, name: str) -> int | None:
        body = name[len(self.prefix):] if name.startswith(self.prefix) else name
        if len(body) < 2 or body[0] not in "AM" or not body[1:].isdigit():
            return None
        key = int(body[1:])
        return key if 0 <= key < self.next_key else None

    def is_video(self, key: int) -> bool:
        return self.video_every > 0 and key % self.video_every == 0

    def is_live_photo(self, key: int) -> bool:
        return not self.is_video(key) and key % 3 == 0

    def is_gif(self, key: int) -> bool:
        return not self.is_video(key) and not self.is_live_photo(key) and key % 29 == 7

    def master_item_type(self, key: int) -> str:
        if self.is_video(key):
            return "com.apple.quicktime-movie"
        return "com.compuserve.gif" if self.is_gif(key) else "public.heic"

    def subtype_fields(self, key: int) -> dict[str, int]:
        """CPLAsset subtype fields, encoded as the members of iCloud's smart albums are."""
        if self.is_gif(key):
            return {"assetSubtype": 0, "assetSubtypeV2": 0}
        if self.is_live_photo(key):
            return {"assetSubtype": 0, "assetSubtypeV2": 2}
        if self.is_video(key):
            sub = {2: 100, 3: 101}.get(key // self.video_every % 5, 0)  # Slo-mo, Time-lapse
            return {"assetSubtype": sub, "assetSubtypeV2": sub}
        if key % 19 == 1:
            return {"assetSubtype": 1, "assetSubtypeV2": 1}  # Panorama
        if key % 19 == 2:
            return {"assetSubtype": 0, "assetSubtypeV2": 3}  # Screenshot
        if key % 23 == 4:
            return {"assetSubtype": 0, "assetSubtypeV2": 0, "burstFlags": 16}  # Burst
        if key % 17 == 5:
            return {"assetSubtype": 0, "assetSubtypeV2": 0, "adjustmentRenderType": 26626}  # Portrait
        if key % 17 == 6:  # an edit without the Portrait bit
            return {"assetSubtype": 0, "assetSubtypeV2": 0, "adjustmentRenderType": 26624}
        return {"assetSubtype": 0, "assetSubtypeV2": 0}

    def expected_media_kinds(self, key: int) -> int:
        """assets.media_kinds that sync must store for ``key`` (bits from server.py)."""
        kinds = 1 if self.is_video(key) else 0
        kinds |= 2 if self.is_live_photo(key) else 0
        sub = self.subtype_fields(key)
        kinds |= {1: 8, 3: 128, 100: 32, 101: 16}.get(sub["assetSubtypeV2"], 0)
        kinds |= 64 if sub.get("burstFlags") else 0
        kinds |= 4 if sub.get("adjustmentRenderType", 0) & 2 else 0
        kinds |= 256 if self.is_gif(key) else 0
        return kinds

    def video_duration_sec(self, key: int) -> float:
        """Fixture runtime in seconds; CloudKit records encode it in milliseconds."""
        return (key % 4000) + 0.4

    def created_at(self, key: int) -> dt.datetime:
        return T0 + dt.timedelta(seconds=key * self.step_sec)

    def exists(self, key: int) -> bool:
        return key not in self.gone

    def live_names(self) -> set[str]:
        with self.lock:
            return {self.asset_name(k) for k in self.live}

    # --- tokens ---------------------------------------------------------
    def token(self, pos: int | None = None) -> str:
        return f"tok-{self.name}-{len(self.changes) if pos is None else pos}"

    def token_pos(self, token: str | None) -> int | None:
        if not token:
            return 0
        head = f"tok-{self.name}-"
        if not token.startswith(head) or not token[len(head):].isdigit():
            return None
        pos = int(token[len(head):])
        return pos if pos <= len(self.changes) else None

    # --- hooks ----------------------------------------------------------
    def rpc(self, kind: str, size: int, *, offset: int = -1) -> None:
        with self.lock:
            self.rpc_counts[kind] = self.rpc_counts.get(kind, 0) + 1
            if kind == "lookup":
                self.lookup_names += size
        if self.fault_hook is not None:
            self.fault_hook(kind, offset)
        if self.rpc_latency:
            time.sleep(self.rpc_latency)

    def download(self, asset: FakeAsset, version: str) -> bytes:
        if self.download_hook is not None:
            self.download_hook(asset, version)
        if self.download_latency:
            time.sleep(self.download_latency)
        with self.lock:
            self.downloads.append((asset.asset_id, version))
        return b"\xff\xd8\xff\xe0FAKEJPEG:" + asset.asset_id.encode() + b":" + version.encode()

    # --- remote mutations (each one is logged for changes/zone) ----------
    def _log_asset(self, key: int, *, with_master: bool) -> None:
        self.changes.append((self.asset_name(key), "CPLAsset", False))
        if with_master:
            self.changes.append((self.master_name(key), "CPLMaster", False))

    def add_new(self, count: int) -> list[int]:
        """Photos taken now: newest, prepended to the album."""
        with self.lock:
            keys = list(range(self.next_key, self.next_key + count))
            self.next_key += count
            self.live = array("q", reversed(keys)) + self.live
            for key in keys:
                self._log_asset(key, with_master=True)
            return keys

    def _drop_live(self, keys: set[int]) -> None:
        self.live = array("q", (k for k in self.live if k not in keys))

    def remove_permanently(self, keys: list[int], *, typed_masters: bool = False) -> None:
        """Expunged from iCloud: tombstones for asset and master (record_type None, as
        pyicloud reports CKTombstoneRecord). ``typed_masters`` instead reports only the
        masters, as deleted CPLMaster records, to exercise the by-master path."""
        with self.lock:
            ks = set(keys)
            self._drop_live(ks)
            self.trashed = [k for k in self.trashed if k not in ks]
            self.gone |= ks
            for key in keys:
                if typed_masters:
                    self.changes.append((self.master_name(key), "CPLMaster", True))
                    continue
                self.changes.append((self.asset_name(key), None, True))
                self.changes.append((self.master_name(key), None, True))

    def soft_delete(self, keys: list[int], *, expunge_ms: int | None = None, log: bool = True) -> None:
        """Moved to Recently Deleted: the CPLAsset changes with isDeleted=1. ``log=False``
        leaves it out of changes/zone, as for a delete no delta will report."""
        with self.lock:
            self._drop_live(set(keys))
            for key in keys:
                over = self.overrides.setdefault(key, {})
                over["deleted"] = True
                if expunge_ms is not None:
                    over["expunge_ms"] = expunge_ms
                if key not in self.trashed:
                    self.trashed.append(key)
                if log:
                    self._log_asset(key, with_master=False)

    def restore(self, keys: list[int]) -> None:
        """Recovered from Recently Deleted: the CPLAsset changes with isDeleted=0."""
        with self.lock:
            ks = set(keys)
            self.trashed = [k for k in self.trashed if k not in ks]
            self.live = array("q", sorted(set(self.live) | ks, reverse=True))
            for key in keys:
                self.overrides.setdefault(key, {})["deleted"] = False
                self.overrides[key].pop("expunge_ms", None)
                self._log_asset(key, with_master=False)

    def set_favorite(self, keys: list[int], value: bool = True) -> None:
        with self.lock:
            for key in keys:
                self.overrides.setdefault(key, {})["favorite"] = value
                self._log_asset(key, with_master=False)

    def edit(self, keys: list[int]) -> None:
        """An edit on the phone: new derivative checksums."""
        with self.lock:
            for key in keys:
                over = self.overrides.setdefault(key, {})
                over["rev"] = over.get("rev", 0) + 1
                self._log_asset(key, with_master=True)

    def add_album(self, album_id: str, keys: list[int]) -> None:
        with self.lock:
            self.albums[album_id] = {"title": f"Album {album_id}", "rev": 1, "members": set()}
            self.changes.append((album_id, "CPLAlbum", False))
            self.add_to_album(album_id, keys)

    def rename_album(self, album_id: str, title: str) -> None:
        with self.lock:
            self.albums[album_id].update(title=title, rev=self.albums[album_id]["rev"] + 1)
            self.changes.append((album_id, "CPLAlbum", False))

    def add_to_album(self, album_id: str, keys: list[int]) -> None:
        with self.lock:
            self.albums[album_id]["members"] |= set(keys)
            for key in keys:
                self.changes.append((f"{self.asset_name(key)}-IN-{album_id}", "CPLContainerRelation", False))

    def remove_from_album(self, album_id: str, keys: list[int]) -> None:
        with self.lock:
            self.albums[album_id]["members"] -= set(keys)
            for key in keys:
                self.changes.append((f"{self.asset_name(key)}-IN-{album_id}", None, True))

    def delete_album(self, album_id: str) -> None:
        with self.lock:
            self.remove_from_album(album_id, sorted(self.albums[album_id]["members"]))
            del self.albums[album_id]
            self.deleted_albums.add(album_id)
            self.changes.append((album_id, None, True))

    def set_faces(self, photo: int | str, faces: bytes | None) -> None:
        """Somebody confirmed or corrected faces in a photo, by key or record name; None takes
        the field away. A name not of this zone is the record iCloud keeps here of a Shared
        Library photo, which the photo delta passes over (it has no master)."""
        name = self.asset_name(photo) if isinstance(photo, int) else photo
        with self.lock:
            if self.key_for_name(name) is None:
                self.stand_ins.add(name)
            self.faces.pop(name, None)
            if faces is not None:
                self.faces[name] = faces
            self.changes.append((name, "CPLAsset", False))

    def touch_stand_ins(self, names: list[str]) -> None:
        """Apple's devices changed the Personal Library's stand-ins of these Shared Library
        photos, as they keep doing (#793). A stand-in has no master, so a lookup finds no photo
        in it. A name of this zone's own photo: the photo moved to the Shared Library."""
        with self.lock:
            for name in names:
                key = self.key_for_name(name)
                if key is not None:
                    self._drop_live({key})
                    self.lookup_missing.add(name)
                self.stand_ins.add(name)
                self.changes.append((name, "CPLAsset", False))

    def purge_stand_ins(self, names: list[str]) -> None:
        """Their Shared Library photos were purged: the stand-ins go too, with a tombstone (#741)."""
        with self.lock:
            for name in names:
                key = self.key_for_name(name)
                if key is not None:
                    self.gone.add(key)
                self.changes.append((name, None, True))

    def faces_record(self, name: str, desired_keys: list[str]) -> dict[str, Any]:
        faces = self.faces.get(name)
        fields = {} if faces is None or "faces" not in desired_keys else {
            "faces": {"type": "ENCRYPTED_BYTES", "value": base64.b64encode(faces).decode()}}
        return {"recordName": name, "recordType": "CPLAsset", "fields": fields}

    def _log_person(self, name: str, rtype: str, **fields: tuple[str, Any]) -> None:
        with self.lock:
            record = self.people.setdefault(name, {"recordName": name, "recordType": rtype, "fields": {}})
            record["fields"].update({k: {"type": kind, "value": value} for k, (kind, value) in fields.items()})
            self.changes.append((name, rtype, False))

    def set_person(self, person_id: str, name: str = "", *, merged_into: str = "", **fields: tuple[str, Any]) -> None:
        """Add or change a person."""
        text = base64.b64encode(name.encode()).decode()
        if merged_into:
            fields["mergeTargetRef"] = ("REFERENCE", {"recordName": merged_into, "action": "NONE",
                                                      "zoneID": {"zoneName": self.name}})
        self._log_person(person_id, "CPLPerson", **{
            "personFullNameEnc": ("ENCRYPTED_BYTES", text), "displayName": ("ENCRYPTED_BYTES", text),
            "personType": ("INT64", 0), "verifiedType": ("INT64", 1 if name else 2), "manualSortOrder": ("INT64", 0),
            "detectionTypeEnc": ("ENCRYPTED_BYTES", base64.b64encode(
                plistlib.dumps(1, fmt=plistlib.FMT_BINARY)).decode()),
            "recordModificationDate": ("TIMESTAMP", 1_700_000_000_000)} | fields)

    def set_crop(self, crop_id: str, person_id: str, *, rev: int = 1) -> None:
        """Add or change a face crop."""
        self._log_person(
            crop_id, "CPLFaceCrop",
            personRef=("REFERENCE", {"recordName": person_id, "action": "NONE", "zoneID": {"zoneName": self.name}}),
            resFaceCropRes=("ASSETID", {"fileChecksum": f"{crop_id}.{rev}", "size": len(self.crop_file(crop_id, rev))}),
            resFaceCropFileSize=("INT64", len(self.crop_file(crop_id, rev))),
            resFaceCropFingerprint=("STRING", f"{crop_id}.{rev}"), type=("INT64", 12),
            recordModificationDate=("TIMESTAMP", 1_700_000_000_000))

    def delete_people(self, *names: str) -> None:
        with self.lock:
            for name in names:
                del self.people[name]
                self.changes.append((name, None, True))

    def crop_file(self, crop_id: str, rev: int | None = None) -> bytes:
        checksum = (f"{crop_id}.{rev}" if rev is not None
                    else self.people[crop_id]["fields"]["resFaceCropFingerprint"]["value"])
        return b"\xff\xd8\xffFACE:" + checksum.encode()

    def person_record(self, name: str, desired_keys: list[str] | None) -> dict[str, Any]:
        record = self.people[name]
        fields = {k: v for k, v in record["fields"].items() if desired_keys is None or k in desired_keys}
        if "resFaceCropRes" in fields:
            self.crop_urls += 1
            fields["resFaceCropRes"] = {"type": "ASSETID", "value": fields["resFaceCropRes"]["value"] | {
                "downloadURL": f"https://fake.icloud-content.com/{name}/{self.crop_urls}"}}
        return record | {"fields": fields}

    def face_crop_request(self, method: str, url: str, **_: Any) -> Any:
        assert method == "GET"
        crop_id, number = url.split("/")[-2:]
        self.crop_requests.append(crop_id)
        self.rpc("face", 0)
        status = self.crop_status.get(crop_id, 410 if int(number) <= self.crop_urls_expired_up_to else 200)
        return SimpleNamespace(status_code=status, content=self.crop_file(crop_id) if status == 200 else b"")

    def visible_members(self, album_id: str) -> list[int]:
        return sorted(self.albums[album_id]["members"] & set(self.live))

    def random_live_keys(self, rng: random.Random, count: int) -> list[int]:
        with self.lock:
            return rng.sample(list(self.live), min(count, len(self.live)))


class FakePhotos:
    def __init__(self, libraries: dict[str, FakeLibrary]) -> None:
        self.libraries = libraries


class FakeService:
    """Stand-in for PyiCloudService with a cached trusted session."""

    def __init__(self, zones: list[FakeZone]) -> None:
        self.session = SimpleNamespace(data={"session_token": "fake"})
        self.is_trusted_session = True
        self.requires_2fa = False
        libs: dict[str, FakeLibrary] = {}
        for zone in zones:
            key = "root" if zone.name == "PrimarySync" else f"shared:{zone.name}"
            libs[key] = FakeLibrary(zone)
        self.photos = FakePhotos(libs)

    def _validate_token(self) -> dict:
        return {}

    def _update_state(self) -> None:
        pass

    def library(self, zone_name: str) -> FakeLibrary:
        for lib in self.photos.libraries.values():
            if lib.zone.name == zone_name:
                return lib
        raise KeyError(zone_name)


def build_zone_at_epoch(count: int, epoch: int, *, seed: int = 7, churn_pct: float = 1.0, **kwargs: Any) -> FakeZone:
    """A zone after ``epoch`` deterministic rounds of remote churn between app runs.

    Each round adds new photos, expunges a few and soft-deletes a few at random
    positions, so a crawl resumed in a later round sees rows shift both ways.
    """
    zone = FakeZone(count=count, **kwargs)
    for e in range(epoch):
        churn(zone, random.Random(seed * 1000 + e), pct=churn_pct)
    return zone


def churn(zone: FakeZone, rng: random.Random, *, pct: float = 1.0, added: int = 0, removed: int = 0, soft: int = 0) -> None:
    n = max(1, int(len(zone.live) * pct / 100.0))
    zone.add_new(added or n)
    zone.remove_permanently(zone.random_live_keys(rng, removed or n))
    zone.soft_delete(zone.random_live_keys(rng, soft or max(1, n // 2)))
