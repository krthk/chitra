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
of its end. A photo's asset and master come with the fields ``records/lookup`` gives of
them, as a sample of a real account's did (#825). A deletion without a type is a
``CKTombstoneRecord``. One record that the models can't parse (``unreadable``) fails its whole answer, as in
pyicloud. The Personal Library's stand-ins of Shared Library photos
(``touch_stand_ins``) carry ``isSparsePrivateRecord`` (#793).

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

A Shared Library's zone can say who added each photo (``contributors``, of its CPLAsset record) and
have a share record that lists its members (``set_share``), with the personal data and keys iCloud
sends in it, so that a test can look for them where they must not be. Assumed, not checked against a
live account: the delta reports a change of the share record like any other.

The faces confirmed in a photo are bytes in its CPLAsset record (``set_faces``), which the filtered
feed serves too; a photo is in it once something about it changed, as in the photo delta.

Of a burst (``add_burst``) every list has only the top photo and the picked frames; changes/zone and
``records/lookup`` have the others too (seen live, #29). The filtered feed serves them from ``burstId`` on.
"""

from __future__ import annotations

import base64
import datetime as dt
import http.client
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
from pydantic import ValidationError
from pyicloud.common.cloudkit.models import (
    CKErrorItem,
    CKLookupResponse,
    CKRecord,
    CKZoneChangesResponse,
    CKZoneChangesZone,
)
from pyicloud.services.photos import PhotoAsset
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


def file_answer(status: int, content: bytes) -> Any:
    return SimpleNamespace(status_code=status, headers={}, content=content, close=lambda: None,
                           iter_content=lambda _size: [content])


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
        message = http.client.HTTPMessage()  # as urllib3 keeps it, or requests takes no Set-Cookie
        for name, value in resp.headers.items():
            message[name] = value
        resp.raw._original_response = SimpleNamespace(msg=message)  # type: ignore[attr-defined]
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


def _field(name: str, value: Any) -> dict[str, Any]:
    """A record's field as iCloud sends it. A value of a field ending in "Enc" is base64 already."""
    kind = ("ENCRYPTED_BYTES" if name.endswith("Enc") or name == "faces"
            else "TIMESTAMP" if name in ("assetDate", "addedDate", "dateExpunged", "lastSharedDate")
            else "REFERENCE_LIST" if name == "contributors"
            else "REFERENCE" if name.endswith("Ref") else "ASSETID" if isinstance(value, dict)
            else "INT64" if isinstance(value, int) else "STRING")
    return {"type": kind, "value": value}


class FakeAsset(PhotoAsset):
    """pyicloud's own photo, of the records iCloud sent, or else of the zone's as they are now."""

    def __init__(self, zone: "FakeZone", key: int, asset_record: Any = None, master_record: Any = None) -> None:
        if asset_record is None:
            asset_record = zone.photo_record(zone.asset_name(key))
            master_record = zone.photo_record(zone.master_name(zone.master_key(key)))
        # Only for the files as edited, which have links: the others see download().
        service: Any = SimpleNamespace(session=SimpleNamespace(request_raw=zone.edited_file_request))
        super().__init__(service, master_record, asset_record)
        self._zone = zone

    def download(self, version: str = "original", **_: Any) -> bytes:
        return self._zone.download(self, version)


class _FakeClient:
    def __init__(self, zone: "FakeZone") -> None:
        self._zone = zone

    def lookup(self, *, record_names: list[str], zone_id: Any, desired_keys: Any = None) -> Any:
        del zone_id
        zone = self._zone
        if record_names == ["cloudkit.zoneshare"]:
            zone.rpc("share", 1)
            if isinstance(zone.share, Exception):
                raise zone.share
            return SimpleNamespace(records=[
                CKErrorItem(recordName=record_names[0], serverErrorCode=zone.share) if isinstance(zone.share, str)
                else CKRecord.model_validate(zone.share)])
        zone.rpc("lookup", len(record_names))
        records: list[dict[str, Any]] = []
        for rn in record_names:
            if rn in zone.albums:
                records.append(zone.album_record(rn))
                continue
            if rn in zone.deleted_albums:
                records.append({"recordName": rn, "deleted": True})
                continue
            if rn in zone.people:
                records.append(zone.person_record(rn, desired_keys))
                continue
            key = zone.key_for_name(rn)
            if key is None or not zone.exists(key):
                continue
            if rn in zone.record_errors:
                records.append({"recordName": rn, "serverErrorCode": zone.record_errors[rn]})
                continue
            if rn in zone.lookup_missing:
                continue
            if rn in zone.lookup_tombstones:
                records.append({"recordName": rn, "deleted": True})
                continue
            records.append(zone.photo_record(rn, desired_keys))
        return zone.parse(CKLookupResponse, {"records": zone.sent(records)})

    def query(self, *, query: Any, **_: Any) -> Any:
        """Only for people, which no index lists."""
        raise PhotosApiError(f"no such index: {query.recordType}", status=400)

    def iter_changes(self, *, zone_req: Any) -> Iterator[CKZoneChangesZone]:
        """changes/zone, a record once, where it last changed. Unfiltered, the photos' delta.
        Filtered (``desiredRecordTypes``), for the people, for the photos' faces or for bursts."""
        zone = self._zone
        token = zone_req.syncToken
        if zone_req.desiredRecordTypes is None:
            yield from self._photo_changes(token)
            return
        kind = ("people" if "CPLAsset" not in zone_req.desiredRecordTypes
                else "bursts" if "burstId" in zone_req.desiredKeys else "faces")
        while True:
            getattr(zone, f"{kind}_requests").append(token)
            zone.rpc(kind, 0)
            pos = zone.token_pos(token)
            if pos is None:
                raise _stale_token()
            with zone.lock:
                end = min(len(zone.changes), pos + zone.changes_page)
                records = []
                for name, rtype, deleted in zone.last_changes(pos, end):
                    if deleted:
                        records.append({"recordName": name, "deleted": True})
                    elif rtype in zone_req.desiredRecordTypes:
                        records.append({"people": zone.person_record, "faces": zone.faces_record,
                                        "bursts": zone.photo_record}[kind](name, zone_req.desiredKeys))
                more = end < len(zone.changes)
            token = zone.token(end)
            yield zone.parse(CKZoneChangesResponse, {"zones": [{
                "zoneID": {"zoneName": zone.name}, "syncToken": token, "moreComing": more,
                "records": zone.sent(records)}]}).zones[0]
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
                records = [zone.fed_record(*change) for change in zone.last_changes(pos, end)
                           if change[0] not in zone.feed_leaves_out]
                more = end < len(zone.changes)
            token = zone.token(end)
            yield zone.parse(CKZoneChangesResponse, {"zones": [{
                "zoneID": {"zoneName": zone.name}, "syncToken": token, "moreComing": more,
                "records": zone.sent(records)}]}).zones[0]
            if not more:
                return


def _stale_token() -> PhotosApiError:
    return PhotosApiError("Zone changes failed: BAD_REQUEST (sync token)", status=400)


class FakeAlbum:
    """The ``lib.all`` smart album: newest first, without the hidden, the deleted and a burst's other frames."""

    def __init__(self, zone: "FakeZone") -> None:
        self._zone = zone
        self._client = _FakeClient(zone)

    def __len__(self) -> int:
        return len(self._zone.listed())

    def _get_photos_at(self, offset: int, direction: Any, page_size: int) -> Iterator[FakeAsset]:
        del direction
        zone = self._zone
        zone.rpc("query", page_size, offset=offset)
        with zone.lock:
            keys = list(zone.listed()[offset : offset + page_size])
        for key in keys:
            yield FakeAsset(zone, key)

    @property
    def photos(self) -> Iterator[FakeAsset]:
        for key in list(self._zone.listed()):
            yield FakeAsset(self._zone, key)

    def _process_photo_list_response(self, records: list[Any]) -> Iterator[FakeAsset]:
        zone = self._zone
        masters: dict[str, Any] = {}
        assets_by_master: dict[str, list[Any]] = {}
        for rec in records:
            if not isinstance(rec, CKRecord):  # a tombstone or an error entry
                continue
            if rec.recordType == "CPLAsset":
                mref = rec.fields.get_value("masterRef")
                assets_by_master.setdefault(getattr(mref, "recordName", ""), []).append(rec)
            elif rec.recordType == "CPLMaster":
                masters[rec.recordName] = rec
        for mname, master in masters.items():
            for rec in assets_by_master.get(mname, ()):
                key = zone.key_for_name(rec.recordName)
                if key is not None:
                    yield FakeAsset(zone, key, rec, master)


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
            keys = zone.listed(zone.trashed)[start : start + page_size]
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
            return [self.zone.album_record(album_id) for album_id in self.zone.albums]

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
        self._last_change: dict[str, int] = {}  # where each record is last in ``changes``,
        self._last_change_of = 0  # and the length ``changes`` had then
        # Record names the photos' delta sends without their fields, so that a sync must look them up,
        # and those it doesn't send though they changed.
        self.feed_without_fields: set[str] = set()
        self.feed_leaves_out: set[str] = set()
        # By record name: fields the photos' delta sends with another value than a lookup, or with None
        # leaves out, and the serverErrorCode it sends in the record's place.
        self.feed_fields: dict[str, dict[str, Any]] = {}
        self.feed_errors: dict[str, str] = {}
        self.rpc_counts: dict[str, int] = {"query": 0, "lookup": 0, "changes": 0}
        self.lookup_names = 0
        self.downloads: list[tuple[str, str]] = []
        self.fault_hook: Callable[[str, int], None] | None = None
        self.deleted_index_behind: set[int] = set()  # still listed, as deleted, after a restore
        self.deleted_index_ignores_rank = False  # a Recently Deleted index that answers every page alike
        self.unreadable: set[str] = set()  # records that pyicloud can't parse, in changes/zone and lookups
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
        self.bursts_requests: list[str | None] = []
        self.crop_urls = 0  # numbers the download URLs, of which each reply has new ones
        self.crop_urls_expired_up_to = 0
        self.crop_status: dict[str, int] = {}  # crop -> the HTTP error its file answers with
        self.crop_requests: list[str] = []  # crops whose file was asked for
        self.contributors: dict[int, list[str]] = {}  # by key: the userRecordNames of who added the photo
        # The share record, or what a lookup of it gives instead: a serverErrorCode or an exception.
        self.share: dict[str, Any] | str | Exception = "NOT_FOUND"
        self.shared_masters: dict[int, int] = {}  # a duplicated photo's key -> the key whose master it uses
        self.edits_without_files: set[int] = set()  # photos marked as edited whose files iCloud doesn't have
        self.edited_urls = 0  # numbers the links of the files as edited, of which each record has new ones
        self.edited_urls_expired_up_to = 0
        self.edited_file_status: dict[str, int] = {}  # file, as resJPEGMed -> the HTTP error it answers with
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

    def subtype_fields(self, key: int) -> dict[str, Any]:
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
            return {"assetSubtype": 0, "assetSubtypeV2": 0, "burstFlags": 16, "burstId": f"burst-{key}"}  # Burst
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

    def last_changes(self, pos: int, end: int) -> list[tuple[str, str | None, bool]]:
        """The changes from ``pos`` to ``end``, without a record that changed again since."""
        for i in range(self._last_change_of, len(self.changes)):
            self._last_change[self.changes[i][0]] = i
        self._last_change_of = len(self.changes)
        return [change for i, change in enumerate(self.changes[pos:end], pos) if self._last_change[change[0]] == i]

    # --- hooks ----------------------------------------------------------
    def sent(self, records: list[dict[str, Any]]) -> list[dict[str, Any]]:
        """These records as an answer has them: the ``unreadable`` ones in a form that pyicloud can't parse."""
        return [rec | {"fields": "not fields"} if rec["recordName"] in self.unreadable else rec for rec in records]

    @staticmethod
    def parse(model: Any, answer: dict[str, Any]) -> Any:
        """The answer as pyicloud's Photos client gives it, which refuses the whole of it for one bad record."""
        try:
            return model.model_validate(answer)
        except ValidationError as exc:
            raise PhotosApiError("Response validation failed", payload=answer) from exc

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
        return self.photo_file(asset.asset_id, version)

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

    def add_burst(self, burst_id: str, *flags: int) -> list[int]:
        """A burst taken now, a frame for each of these burstFlags."""
        with self.lock:
            keys = self.add_new(len(flags))
            self.asset_details |= {k: {"burstId": burst_id, "burstFlags": f} for k, f in zip(keys, flags)}
            return keys

    def listed(self, keys: Any = None) -> Any:
        """Those of these keys (the live ones) that iCloud's lists have."""
        keys = self.live if keys is None else keys
        left_out = {k for k, d in self.asset_details.items() if d.get("burstId") and not d.get("burstFlags", 0) & 24}
        return [k for k in keys if k not in left_out] if left_out else keys

    def add_new_without_fields(self, count: int) -> list[int]:
        """Photos taken now whose records the photos' delta sends without their fields."""
        with self.lock:
            keys = self.add_new(count)
            self.feed_without_fields.update(name(k) for k in keys for name in (self.asset_name, self.master_name))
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
        """An edit on the phone. Its files are the CPLAsset's, so its CPLMaster is assumed not to change."""
        with self.lock:
            for key in keys:
                over = self.overrides.setdefault(key, {})
                over["rev"] = over["edits"] = over.get("edits", 0) + 1
                self._log_asset(key, with_master=False)

    def revert(self, keys: list[int]) -> None:
        """Revert to Original on the phone: the CPLAsset has no files of its own any more."""
        with self.lock:
            for key in keys:
                self.overrides[key].pop("rev")
                self._log_asset(key, with_master=False)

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

    def set_share(self, members: dict[str, tuple[str | None, str | None] | None], me: str = "") -> None:
        """The share record lists these members, userRecordName -> given and family name, or None without
        ``nameComponents``; the user is ``me``."""
        def participant(user: str) -> dict[str, Any]:
            identity: dict[str, Any] = {"userRecordName": user, "lookupInfo": {
                "emailAddress": f"mail-of{user}@example.com", "phoneNumber": f"phone-of{user}"}}
            if (name := members.get(user)) is not None:
                identity["nameComponents"] = {k: v for k, v in zip(("givenName", "familyName"), name) if v is not None}
            return {"participantId": f"participant-of{user}", "userIdentity": identity, "type": "USER",
                    "acceptanceStatus": "ACCEPTED", "outOfNetworkPrivateKey": f"key-of{user}"}

        with self.lock:
            self.share = {"recordName": "cloudkit.zoneshare", "recordType": "cloudkit.share", "fields": {},
                          "shortGUID": "share-guid", "shortTokenHash": "share-token",
                          "participants": [participant(user) for user in members]}
            if me:
                self.share["currentUserParticipant"] = participant(me)
            self.changes.append(("cloudkit.zoneshare", "cloudkit.share", False))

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

    def album_record(self, album_id: str) -> dict[str, Any]:
        """The CPLAlbum record of this album, as the listing and records/lookup send it."""
        album = self.albums[album_id]
        return {"recordName": album_id, "recordType": "CPLAlbum", "recordChangeTag": f"tag{album['rev']}",
                "fields": {"albumNameEnc": {"type": "ENCRYPTED_BYTES",
                                            "value": base64.b64encode(album["title"].encode()).decode()},
                           "albumType": {"type": "INT64", "value": 0},
                           "position": {"type": "INT64", "value": list(self.albums).index(album_id)}}}

    def photo_record(self, name: str, desired_keys: list[str] | None = None) -> dict[str, Any]:
        """The CPLAsset or CPLMaster record of this name, as records/lookup and changes/zone send it."""
        key = self.key_for_name(name)
        fields: dict[str, Any]
        if name in self.stand_ins:
            rtype, fields = "CPLAsset", {"isSparsePrivateRecord": 1}
        elif key is not None and name == self.master_name(key):
            rtype = "CPLMaster"
            ext = "MOV" if self.is_video(key) else "GIF" if self.is_gif(key) else "HEIC"
            fields = {"filenameEnc": base64.b64encode(f"IMG_{key:07d}.{ext}".encode()).decode(),
                      "itemType": self.master_item_type(key)}
            for file in ("resOriginal", "resJPEGThumb", "resJPEGMed", *(["resVidSmall"] if self.is_video(key) else [])):
                fields |= self._file(file, key)
            if self.is_live_photo(key):
                fields |= self._file("resOriginalVidCompl", key) | {
                    "resOriginalVidComplFileType": "com.apple.quicktime-movie"}
            fields |= self.master_details.get(key, {})
        elif key is not None:
            rtype, over = "CPLAsset", self.overrides.get(key, {})
            taken = int(self.created_at(key).timestamp() * 1000)
            fields = {"masterRef": {"recordName": self.master_name(self.master_key(key)), "action": "DELETE_SELF"},
                      "assetDate": taken, "addedDate": taken, "timeZoneOffset": 3600 * ((key % 5) - 2),
                      "isFavorite": int(over.get("favorite", key % 17 == 0)),
                      "isHidden": int(over.get("hidden", False)), "isDeleted": int(over.get("deleted", False))}
            if "expunge_ms" in over:
                fields["dateExpunged"] = over["expunge_ms"]
            if rev := over.get("rev"):  # the files of an edit; the CPLMaster keeps those as taken
                fields["adjustmentType"] = "com.apple.photo"
                files = ["resJPEGFull", "resJPEGMed", "resJPEGThumb"]  # of a video: its poster
                if key in self.edits_without_files:
                    files = []
                for file in files + (["resVidFull", "resVidMed"] if self.is_video(key) else []):
                    fields |= self._file(file, key, f".{rev}")
                    if file in files:
                        self.edited_urls += 1
                        fields[f"{file}Res"]["downloadURL"] = (
                            f"https://fake.icloud-content.com/{name}/{file}.{rev}/{self.edited_urls}")
            if self.is_video(key):
                fields["duration"] = round(self.video_duration_sec(key) * 1000)
            fields |= self.subtype_fields(key) | self.asset_details.get(key, {})
            if key in self.contributors:
                fields["contributors"] = [{"recordName": user, "action": "NONE", "zoneID": {"zoneName": self.name}}
                                          for user in self.contributors[key]]
            if name in self.faces:
                fields["faces"] = base64.b64encode(self.faces[name]).decode()
        else:
            raise KeyError(name)
        return {"recordName": name, "recordType": rtype, "fields": {
            k: _field(k, v) for k, v in fields.items() if desired_keys is None or k in desired_keys}}

    @staticmethod
    def _file(name: str, key: int, rev: str = "") -> dict[str, Any]:
        """The fields of one of a photo's files."""
        width, height = (4032, 3024) if key % 4 else (3024, 4032)
        return {f"{name}Res": {"fileChecksum": f"sum-{name}{key}{rev}", "size": 1000}, f"{name}Width": width,
                f"{name}Height": height, f"{name}Fingerprint": f"{name}{key}{rev}"}

    def fed_record(self, name: str, rtype: str | None, deleted: bool) -> dict[str, Any]:
        """What changes/zone sends for a change: the record as a lookup gives it, unless a test wants otherwise."""
        if name in self.feed_errors:
            return {"recordName": name, "serverErrorCode": self.feed_errors[name]}
        if rtype is None:
            return {"recordName": name, "deleted": True}
        if deleted or rtype not in ("CPLAsset", "CPLMaster"):
            return {"recordName": name, "recordType": rtype, "deleted": deleted, "fields": {}}
        record = self.photo_record(name, [] if name in self.feed_without_fields else None)
        for field, value in self.feed_fields.get(name, {}).items():
            record["fields"].pop(field, None)
            if value is not None:
                record["fields"][field] = _field(field, value)
        return record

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
        return file_answer(status, self.crop_file(crop_id) if status == 200 else b"")

    def edited_file_request(self, method: str, url: str, **_: Any) -> Any:
        """A file as edited, which isn't the CPLMaster's: that is what download() gives."""
        assert method == "GET"
        name, file, number = url.split("/")[-3:]
        with self.lock:
            self.downloads.append((name, file))
        status = self.edited_file_status.get(
            file.partition(".")[0], 410 if int(number) <= self.edited_urls_expired_up_to else 200)
        return file_answer(status, self.photo_file(name, file))

    @staticmethod
    def photo_file(name: str, file: str) -> bytes:
        """What download() gives of a version ("medium"), and iCloud of a file as edited ("resJPEGMed.1")."""
        return b"\xff\xd8\xff\xe0FAKEJPEG:" + name.encode() + b":" + file.encode()

    def visible_members(self, album_id: str) -> list[int]:
        return sorted(self.albums[album_id]["members"] & set(self.listed()))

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
