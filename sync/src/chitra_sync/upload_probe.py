"""Read-write live probe of iCloud Photos uploads (#235).

Uploads, albums and deletion have only been tested against the fake CloudKit in
``sync/tests``. This probe checks what those fakes assume against the signed-in account:
that uploads are accepted, that a re-upload comes back as a duplicate of the same record,
what the read-back records say (date, time zone, size, type, Live Photo pairing), that a
new album shows up in the album listing, that a photo can join it (straight after the upload,
then as the upload queue adds it, and if neither works, which change lets it:
``ALBUM_ADD_VARIANTS``), whether the album's listing then shows it (#303), and how long each
step takes.

It writes to the owner's iCloud library, so it is strictly opt-in: ``./bin/qa live-probe
--uploads`` runs it, after the read-only recheck, and it refuses to run without
``--yes-write-to-icloud``, in CI, or offline. It reuses the cached session and never signs
in or prompts. It uploads only the synthetic files in ``fixtures/upload-probe/``, each made
unique per run, and then moves what it uploaded to Recently Deleted and deletes its album.
To compare its records with ones Photos wrote, it reads a few album members of the owner's and
reports their field names and types, never a value (``photos_fields``).
The report names no Apple ID, record name, token or real date.
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import secrets
import shutil
import struct
import sys
import tempfile
import time
import traceback
import zlib
from collections import Counter
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable, Iterable

import requests
from pyicloud.common.cloudkit.models import CKZoneIDReq
from pyicloud.exceptions import PyiCloudAuthRequiredException
from pyicloud.services.photos.constants import AlbumTypeEnum, DirectionEnum, ListTypeEnum
from pyicloud.services.photos.exceptions import PhotosAuthError
from pyicloud.services.photos.mappers import decode_encrypted_text, record_field_value
from pyicloud.services.photos.queries import check_indexing_state_query, list_query, parent_filter

from .redact import RedactingTextIO, redact_text

ZONE = "PrimarySync"
OPT_IN_FLAG = "--yes-write-to-icloud"
REPO_MEDIA_DIR = Path(__file__).resolve().parents[3] / "fixtures" / "upload-probe"

# The moment embedded in the JPEG, HEIC, MOV and MP4: 2001-02-03 04:05:06 at +05:30.
EMBEDDED_LOCAL = "2001:02:03 04:05:06"
EMBEDDED_OFFSET = "+05:30"
EMBEDDED_TZ_SEC = 5 * 3600 + 30 * 60
EMBEDDED_MS = int(dt.datetime(2001, 2, 3, 4, 5, 6, tzinfo=dt.timezone(dt.timedelta(seconds=EMBEDDED_TZ_SEC)))
                  .timestamp() * 1000)
# Every file's modified time, which pyicloud sends as lastModDate: 2002-03-04 05:06:07 UTC.
MTIME_MS = int(dt.datetime(2002, 3, 4, 5, 6, 7, tzinfo=dt.timezone.utc).timestamp() * 1000)
WIDTH, HEIGHT = 96, 64
# A read-back date this close to the upload is the upload time.
UPLOAD_TIME_WINDOW_MS = 15 * 60 * 1000
# Past this, the probe uploads nothing more and goes straight to cleanup, well inside
# bin/qa's step timeout (which kills it without a chance to clean up).
RUN_BUDGET_SEC = 15 * 60
# After an upload with an unclear outcome, how far back Recently Added is searched for it.
RECENT_LOOKUP = 50
# The album add (#274), one send each and stopping at the first iCloud takes, so the report says
# what made the difference: the queue's request straight after putAsset (where the third live
# run got ATOMIC_ERROR); then after the read-back, as the upload queue sends it, resends
# included; then these variants of it, changing one thing each; and once more at the end of
# the run. (step suffix, zoneID in the record, atomic batch)
ALBUM_ADD_AS_QUEUE = ("", True, True)
ALBUM_ADD_VARIANTS = (
    (":without_zone_id", False, True),  # the record as pyicloud's add_photo writes it
    (":non_atomic", True, False),  # an atomic batch says only ATOMIC_ERROR; alone, the record says why
)
# The second photo, only ever added as the upload queue adds it: after its read-back. The JPEG's
# relation is usually stored before iCloud has indexed the JPEG, which the queue never does, and
# whether the album's listing shows it may depend on that (#303).
QUEUE_ORDER_LABEL = "png"
# How long to wait for the album's listing to show the photos: five times what wasn't enough (#303).
MEMBER_POLL_SEC = 300.0
# How many of the owner's album members photos_fields reads, and how many albums (empty ones
# included) it lists to find them.
SAMPLE_MEMBERS, SAMPLE_ALBUMS = 20, 10
ALREADY_THERE = ("CONFLICT", "SERVER_RECORD_CHANGED")  # an earlier send was stored after all


@dataclass(frozen=True)
class Sample:
    label: str
    fixture: str  # in fixtures/upload-probe/
    name: str  # uploaded as chitra-probe-<nonce>-<name>
    video: bool = False
    embedded_date: bool = False  # carries EMBEDDED_LOCAL; the others only have the file's mtime


# In upload order. The HEIC and MOV share a name, as an iPhone exports a Live Photo, to see
# whether iCloud pairs them. No DNG: there is no synthetic one (Q29 lists it as unknown).
SAMPLES = (
    Sample("jpeg", "probe.jpg", "photo.jpg", embedded_date=True),
    Sample("png", "probe.png", "no-exif.png"),
    Sample("heic", "probe.heic", "live.HEIC", embedded_date=True),
    Sample("mov", "probe.mov", "live.MOV", video=True, embedded_date=True),
    Sample("gif", "probe.gif", "photo.gif"),
    Sample("tiff", "probe.tiff", "photo.tiff"),
    Sample("webp", "probe.webp", "photo.webp"),
    Sample("mp4", "probe.mp4", "video.mp4", video=True, embedded_date=True),
)
NOT_TESTED_FORMATS = ("dng",)


class ProbeStop(Exception):
    """Carry on no further (cleanup still runs): the session or the network is gone."""


def refusal(opted_in: bool, env: dict[str, str]) -> str | None:
    """Why the probe must not run here, or None."""
    if not opted_in:
        return (f"This probe uploads files to your iCloud library and deletes them again. "
                f"Run it with ./bin/qa live-probe --uploads (or pass {OPT_IN_FLAG}).")
    for var in ("CI", "GITHUB_ACTIONS", "CHITRA_QA_IN_CONTAINER"):
        if env.get(var):
            return f"Refusing to write to iCloud from CI ({var} is set)."
    if env.get("CHITRA_OFFLINE"):
        return "Refusing to run offline (CHITRA_OFFLINE is set)."
    return None


# --- Synthetic files -----------------------------------------------------------------------

def _ifd(entries: list[tuple[int, int, bytes]], offset: int) -> bytes:
    """One big-endian TIFF IFD at ``offset``, its out-of-line values right after it."""
    sizes = {2: 1, 4: 4, 7: 1}  # ASCII, LONG, UNDEFINED
    data_at = offset + 2 + 12 * len(entries) + 4
    head, data = [struct.pack(">H", len(entries))], b""
    for tag, kind, value in sorted(entries):
        if len(value) <= 4:
            field = value.ljust(4, b"\0")
        else:
            field = struct.pack(">I", data_at + len(data))
            data += value + b"\0" * (len(value) % 2)
        head.append(struct.pack(">HHI", tag, kind, len(value) // sizes[kind]) + field)
    return b"".join(head) + b"\0\0\0\0" + data


def exif_app1() -> bytes:
    """A JPEG APP1 segment: DateTimeOriginal and OffsetTimeOriginal of the embedded moment."""
    stamp = EMBEDDED_LOCAL.encode() + b"\0"
    offset = EMBEDDED_OFFSET.encode() + b"\0"

    def ifd0(exif_at: int) -> bytes:
        return _ifd([(0x0132, 2, stamp), (0x8769, 4, struct.pack(">I", exif_at))], 8)

    exif_at = 8 + len(ifd0(0))
    exif = _ifd([(0x9000, 7, b"0232"), (0x9003, 2, stamp), (0x9004, 2, stamp),
                 (0x9010, 2, offset), (0x9011, 2, offset), (0x9012, 2, offset)], exif_at)
    payload = b"Exif\0\0" + b"MM\0\x2a" + struct.pack(">I", 8) + ifd0(exif_at) + exif
    return b"\xff\xe1" + struct.pack(">H", len(payload) + 2) + payload


def _mark(data: bytes, suffix: str, note: bytes) -> bytes:
    """``data`` with ``note`` added where the format keeps comments, so every run's bytes differ.

    iCloud answers bytes it already holds as a duplicate, and a previous run's files may
    still be in Recently Deleted. The pixels stay the same.
    """
    if suffix in (".jpg", ".jpeg"):
        assert data[:2] == b"\xff\xd8", "not a JPEG"
        comment = b"\xff\xfe" + struct.pack(">H", len(note) + 2) + note
        return data[:2] + exif_app1() + comment + data[2:]
    if suffix == ".png":
        assert data[-12:-8] == b"\0\0\0\0" and data[-8:-4] == b"IEND", "not a PNG"
        body = b"tEXt" + b"Comment\0" + note
        chunk = struct.pack(">I", len(note) + 8) + body + struct.pack(">I", zlib.crc32(body))
        return data[:-12] + chunk + data[-12:]
    if suffix == ".gif":
        assert data[:6] == b"GIF89a" and data[-1:] == b"\x3b" and len(note) < 256, "not a GIF89a"
        return data[:-1] + b"\x21\xfe" + bytes([len(note)]) + note + b"\0\x3b"
    if suffix in (".heic", ".mov", ".mp4"):  # ISO base media: a top-level free box at the end
        assert data[4:8] == b"ftyp", "not an ISO media file"
        return data + struct.pack(">I", len(note) + 8) + b"free" + note
    if suffix in (".tif", ".tiff"):  # bytes no IFD points at
        assert data[:4] in (b"II*\0", b"MM\0*"), "not a TIFF"
        return data + note
    if suffix == ".webp":  # an unknown chunk, which needs the extended (VP8X) layout
        assert data[:4] == b"RIFF" and data[8:12] == b"WEBP", "not a WebP"
        chunks = data[12:]
        if chunks[:4] != b"VP8X":
            assert chunks[:4] == b"VP8 ", "unexpected WebP layout"
            vp8x = b"VP8X" + struct.pack("<I", 10) + b"\0\0\0\0" + \
                (WIDTH - 1).to_bytes(3, "little") + (HEIGHT - 1).to_bytes(3, "little")
            chunks = vp8x + chunks
        padded = note + b"\0" * (len(note) % 2)
        chunks += b"CHPR" + struct.pack("<I", len(note)) + padded
        return b"RIFF" + struct.pack("<I", len(chunks) + 4) + b"WEBP" + chunks
    raise ValueError(f"no marker for {suffix}")


def prepare_files(media_dir: Path, work_dir: Path, nonce: str) -> dict[str, Path]:
    """Write this run's files: the fixtures, marked with the nonce, dated MTIME_MS."""
    note = f"Chitra upload probe {nonce} (synthetic test image, #235)".encode()
    files = {}
    for sample in SAMPLES:
        path = work_dir / f"chitra-probe-{nonce}-{sample.name}"
        data = (media_dir / sample.fixture).read_bytes()
        path.write_bytes(_mark(data, Path(sample.fixture).suffix.lower(), note))
        os.utime(path, ns=(MTIME_MS * 1_000_000, MTIME_MS * 1_000_000))
        files[sample.label] = path
    return files


# --- The probe -----------------------------------------------------------------------------

def _local_offset_sec() -> int:
    return int(dt.datetime.now().astimezone().utcoffset().total_seconds())


# The statuses iCloud refuses a session with. pyicloud words 409 and 500 the same way
# ("Authentication required for Account."), but those are a busy zone and a server failure.
SESSION_REFUSED_STATUSES = frozenset({401, 403, 421, 450})


def _status(exc: BaseException) -> int | None:
    """The HTTP status of a failed request: on the error, or in its payload's response."""
    status = getattr(exc, "status", None)
    if not isinstance(status, int):
        payload = getattr(exc, "payload", None)
        response = payload.get("response") if isinstance(payload, dict) else None
        status = response.get("status") if isinstance(response, dict) else None
    return status if isinstance(status, int) else None


def _signed_out(exc: BaseException) -> bool:
    """The session was refused: by the status when there is one, never by pyicloud's wording."""
    from .server import _is_auth_error

    if isinstance(exc, (PyiCloudAuthRequiredException, PhotosAuthError)):
        return True
    status = _status(exc)
    if status is not None:
        return status in SESSION_REFUSED_STATUSES
    return isinstance(exc, Exception) and _is_auth_error(exc)


def _upload_outcome(exc: Exception) -> str:
    """What an upload that raised says about the file: "refused" (iCloud turned the file down),
    "signed_out" (the session was refused), or "unclear" (it may be stored anyway)."""
    if _signed_out(exc):
        return "signed_out"
    status = _status(exc)
    # A 4xx turns the file down; a 5xx is iCloud failing, which may come after storing it.
    if status is not None and 400 <= status < 500 and status != 409:
        return "refused"
    return "unclear"


def _is_fatal(exc: BaseException) -> bool:
    """Lost the session or the network: nothing after this can work."""
    if isinstance(exc, (requests.ConnectionError, requests.Timeout)):
        return True
    if isinstance(exc.__cause__, (requests.ConnectionError, requests.Timeout)):
        return True
    return _signed_out(exc)


class UploadProbe:
    """Runs the steps against one library and builds the redacted report."""

    def __init__(self, library: Any, files: dict[str, Path], nonce: str, *,
                 clock: Callable[[], float] = time.monotonic,
                 wall_ms: Callable[[], int] = lambda: int(time.time() * 1000),
                 sleep: Callable[[float], None] = time.sleep,
                 poll_timeout: float = 60.0, poll_interval: float = 2.0,
                 member_poll_timeout: float = MEMBER_POLL_SEC,
                 budget_sec: float = RUN_BUDGET_SEC,
                 log: Callable[[str], None] = lambda line: print(line, file=sys.stderr, flush=True)) -> None:
        self.lib = library
        self.files = files
        self.nonce = nonce
        self.clock, self.wall_ms, self.sleep, self.log = clock, wall_ms, sleep, log
        self.poll_timeout, self.poll_interval = poll_timeout, poll_interval
        self.member_poll_timeout = member_poll_timeout
        self.deadline = clock() + budget_sec
        self.album_title = f"Chitra upload probe {nonce}"
        self.album_id: str | None = None
        self.results: dict[str, Any] = {}  # label -> putAsset result
        self.created: dict[str, str] = {}  # label -> asset this run created (to clean up)
        self.uploaded_at: dict[str, float] = {}  # label -> clock() when putAsset answered
        self.sent: set[str] = set()  # labels whose album add was sent, whatever came of it
        self.joined: dict[str, str] = {}  # label -> the album add step that made or found the relation
        self.found_there: set[str] = set()  # labels whose relation a later send found already stored
        self.steps: list[dict[str, Any]] = []
        self.manual: list[str] = []
        self._labels: dict[str, str] = {}  # record name -> label, for scrubbing errors

    # --- helpers -------------------------------------------------------------------------

    def _name(self, record_name: str | None, label: str) -> None:
        if record_name:
            self._labels.setdefault(str(record_name), label)

    def _scrub_text(self, text: str) -> str:
        text = redact_text(text).replace(os.path.expanduser("~"), "~")
        for name, label in sorted(self._labels.items(), key=lambda kv: -len(kv[0])):
            text = text.replace(name, f"<{label}>")
        return text

    def scrub(self, exc: BaseException) -> str:
        """An error, without tokens, emails, URLs or record names, and short."""
        return self._scrub_text(f"{type(exc).__name__}: {exc}")[:300]

    def trace(self, where: str, exc: BaseException) -> None:
        """Where it failed, for the log (never the report): each exception's type and frames.

        Messages are left out: they can carry record names and URLs the scrubber doesn't
        know. A failed step's own error line has its scrubbed message."""
        chain: list[BaseException] = []
        current: BaseException | None = exc
        while current is not None and all(current is not seen for seen in chain):
            chain.append(current)
            current = current.__cause__ or (None if current.__suppress_context__ else current.__context__)
        lines = [f"Traceback in {where} (messages left out):"]
        for link in reversed(chain):
            lines.append(f"{type(link).__module__}.{type(link).__qualname__}, raised at:")
            lines.extend(frame.rstrip() for frame in traceback.format_tb(link.__traceback__))
        self.log("\n".join(lines).replace(os.path.expanduser("~"), "~"))

    def step(self, name: str, started: float, ok: bool, **detail: Any) -> dict[str, Any]:
        entry = {"step": name, "ok": ok, "ms": round((self.clock() - started) * 1000), **detail}
        self.steps.append(entry)
        self.log(f"{'ok  ' if ok else 'FAIL'} {name} ({entry['ms']} ms)"
                 + (f": {detail['error']}" if detail.get("error") else ""))
        return entry

    def failed(self, name: str, started: float, exc: BaseException, **detail: Any) -> None:
        self.trace(name, exc)
        self.step(name, started, False, error=self.scrub(exc), **detail)
        if _is_fatal(exc):
            raise ProbeStop(f"{name}: {self.scrub(exc)}") from exc

    def guarded(self, name: str, fn: Callable[..., Any], *args: Any) -> Any:
        """Run one step: whatever it didn't expect fails that step, not the whole run."""
        started = self.clock()
        try:
            return fn(*args)
        except ProbeStop:
            raise
        except Exception as exc:
            self.failed(name, started, exc, unexpected=True)
            return None

    def poll(self, check: Callable[[], bool], timeout: float | None = None) -> bool:
        """Call ``check`` until it holds or the timeout (the poll timeout) passes."""
        end = self.clock() + (self.poll_timeout if timeout is None else timeout)
        while True:
            if check():
                return True
            if self.clock() >= end:
                return False
            self.sleep(self.poll_interval)

    @property
    def client(self) -> Any:
        return self.lib._client

    # --- steps ---------------------------------------------------------------------------

    def preflight(self) -> None:
        started = self.clock()
        client = getattr(self.lib, "_client", None)
        problems = []
        if getattr(self.lib, "zone_id", {}).get("zoneName") != ZONE:
            problems.append("not the Personal library")
        if client is None or not callable(getattr(client, "upload_file", None)) \
                or getattr(client, "_uploader", None) is None:
            problems.append("uploads are not configured for this session")
        if not getattr(self.lib, "correlated_album_creation_available", False):
            problems.append("album creation is unavailable")
        self.step("preflight", started, not problems, problems=problems)
        if problems:
            raise ProbeStop("preflight: " + "; ".join(problems))

    def album_records(self) -> dict[str, Any]:
        """The album listing, as Chitra's album sync reads it."""
        return {str(getattr(r, "recordName", "")): r for r in self.lib._fetch_album_records()}

    def create_album(self) -> None:
        from .writes import create_album

        started = self.clock()
        gaps: list[list[str]] = []
        try:
            self.album_id = create_album(self.lib, self.album_title, recovered=gaps.append)
        except Exception as exc:
            # The album may exist anyway: find it before anything else, so cleanup deletes it.
            self.failed("album_create", started, exc, **self.find_album_after_error())
            return
        self._name(self.album_id, "album")
        # ack_gaps: the fields pyicloud checks that iCloud's reply lacked or had otherwise, the
        # album then found stored as sent (#263). Names only.
        self.step("album_create", started, True, **({"ack_gaps": gaps[0]} if gaps else {}))

        started = self.clock()
        try:
            listed = self.poll(lambda: self._album_live(self.album_records().get(self.album_id)))
        except Exception as exc:
            self.failed("album_listed", started, exc)
            return
        self.step("album_listed", started, listed)

    def find_album_after_error(self) -> dict[str, Any]:
        """Look the album up by its title, unique to this run, waiting as long as for a new
        album to list. One found is tracked as created; anything else, none included (a listing
        can lag), goes to ``manual``. Returns the step's details."""
        manual = f"Look for an album “{self.album_title}” and delete it by hand (in Photos or on icloud.com)."
        found: list[str] = []

        def listed() -> bool:
            found[:] = [album_id for album_id, record in self.album_records().items()
                        if not record_field_value(record, "isDeleted")
                        and decode_encrypted_text(record, "albumNameEnc") == self.album_title]
            return bool(found)
        try:
            self.poll(listed)
        except Exception as exc:
            self.trace("album lookup after error", exc)
            self.manual.append(manual)
            return {"found_after_error": None}
        if len(found) != 1:
            self.manual.append(manual)
            return {"found_after_error": len(found)}
        self.album_id = found[0]
        self._name(self.album_id, "album")
        return {"found_after_error": 1}

    def _album_live(self, record: Any) -> bool:
        if record is None or record_field_value(record, "isDeleted"):
            return False
        album = self.lib._convert_record_to_album(record)
        return album is not None and getattr(album, "name", None) == self.album_title

    def upload(self, sample: Sample) -> Any | None:
        started = self.clock()
        path = self.files[sample.label]
        try:
            result = self.client.upload_file(str(path), zone_name=ZONE)
            self.uploaded_at[sample.label] = self.clock()
        except Exception as exc:
            payload = getattr(exc, "payload", None)
            response = payload.get("response") if isinstance(payload, dict) else None
            response = response if isinstance(response, dict) else {}
            outcome = _upload_outcome(exc)
            found = {"found_after_error": self.find_upload_after_error(sample)} if outcome == "unclear" else {}
            self.failed(f"upload:{sample.label}", started, exc, accepted=False, outcome=outcome,
                        status=response.get("status") or getattr(exc, "status", None),
                        apple_message=redact_text(str(response.get("errorMessage") or ""))[:200], **found)
            return None
        duplicate = bool(getattr(result, "is_duplicate", False))
        asset_id = getattr(result, "cplAsset", None)
        self._name(asset_id, f"{sample.label}-asset")
        self._name(getattr(result, "cplMaster", None), f"{sample.label}-master")
        if asset_id and not duplicate:
            self.created[sample.label] = asset_id  # before anything else, so cleanup finds it
        response = getattr(result, "response", None)
        same_as = next((label for label, other in self.results.items()
                        if asset_id and getattr(other, "cplAsset", None) == asset_id), None)
        self.step(f"upload:{sample.label}", started, bool(asset_id), accepted=bool(asset_id) and not duplicate,
                  duplicate=duplicate, status=getattr(response, "status", None),
                  has_record_names=bool(asset_id and getattr(result, "cplMaster", None)),
                  same_asset_as=same_as, bytes=path.stat().st_size)
        self.results[sample.label] = result
        return result

    def find_upload_after_error(self, sample: Sample, *, label: str | None = None,
                                known: set[str] = frozenset()) -> bool | None:
        """Look for the file among the newest added, by its name unique to this run, waiting as
        long as for a new album to list; ``known`` copies don't count. Found is tracked for
        cleanup as ``label``; not found (indexing can lag) or a failed lookup goes to ``manual``."""
        label = label or sample.label
        name = self.files[sample.label].name
        manual = (f"Look in Recently Added for {'another copy of ' if known else ''}“{name}” and delete it "
                  "by hand (in Photos or on icloud.com).")

        def added() -> bool:
            for i, photo in enumerate(self.lib.recently_added().photos):
                if i >= RECENT_LOOKUP:
                    return False
                photo_id = getattr(photo, "id", None)
                if getattr(photo, "filename", None) == name and photo_id and photo_id not in known:
                    self.created[label] = photo_id
                    self._name(photo_id, f"{label}-asset")
                    return True
            return False
        try:
            found = self.poll(added)
        except Exception as exc:
            self.trace(f"upload lookup after error:{label}", exc)
            self.manual.append(manual)
            return None
        if not found:
            self.manual.append(manual)
        return found

    def since_upload_ms(self, label: str) -> int | None:
        at = self.uploaded_at.get(label)
        return None if at is None else round((self.clock() - at) * 1000)

    def refusal(self, exc: BaseException, record_name: str) -> dict[str, Any]:
        """What iCloud said about the record: its serverErrorCode and reason, and the status."""
        payload = getattr(exc, "payload", None)
        payload = payload if isinstance(payload, dict) else {}
        records = [r for r in payload.get("records") or [] if isinstance(r, dict) and r.get("serverErrorCode")]
        entry = next((r for r in records if r.get("recordName") == record_name), records[0] if records else payload)
        reason = entry.get("reason")
        return {"code": entry.get("serverErrorCode"), "status": _status(exc),
                "reason": self._scrub_text(str(reason))[:200] if reason else None}

    def add_to_album(self, label: str, asset: Any) -> None:
        """After the read-back, with the asset it found, as the upload queue adds it: resends
        included. The queue doesn't add a photo it couldn't read back, and nor does this."""
        from .records import _asset_to_row
        from .writes import add_to_album

        name = f"album_add:{label}"
        if label in self.joined or not self.album_id or label not in self.results:
            return
        started = self.clock()
        if asset is None:
            self.step(name, started, False, error="not read back, so the upload queue wouldn't add it")
            return
        asset_id = _asset_to_row(asset, ZONE).asset_id
        self._name(asset_id, f"{label}-asset")
        detail: dict[str, Any] = {"since_upload_ms": self.since_upload_ms(label)}
        busy: list[dict[str, Any]] = []  # each send iCloud turned down as busy, before it was sent again

        def on_busy(code: str) -> None:
            busy.append({"code": code, "since_upload_ms": self.since_upload_ms(label)})
        self.sent.add(label)
        try:
            already_there = add_to_album(self.lib, asset_id, self.album_id, on_busy=on_busy)
        except Exception as exc:
            self.failed(name, started, exc, **detail, **self.refusal(exc, f"{asset_id}-IN-{self.album_id}"),
                        **({"busy": busy} if busy else {}))
            return
        self.joined[label] = name
        if already_there:
            self.found_there.add(label)
        self.step(name, started, True, **detail, **({"busy": busy} if busy else {}),
                  **({"already_there": True} if already_there else {}))

    def send_relation(self, label: str, prefix: str, variants: tuple[tuple[str, bool, bool], ...]) -> None:
        """The album add, sent once per variant until iCloud takes it, if the photo hasn't joined
        yet. Each send is its own step, with what iCloud answered and when."""
        from .writes import album_relation

        asset_id = self.created.get(label)
        if label in self.joined or not self.album_id or not asset_id or label not in self.results:
            return
        for suffix, zone_in_record, atomic in variants:
            name = f"album_add:{label}{prefix}{suffix}"
            operation = album_relation(self.lib, asset_id, self.album_id)
            if not zone_in_record:
                operation = operation.model_copy(update={"record": operation.record.model_copy(update={"zoneID": None})})
            relation = operation.record.recordName
            detail: dict[str, Any] = {"since_upload_ms": self.since_upload_ms(label),
                                      "zone_id_in_record": zone_in_record, "atomic": atomic}
            started = self.clock()
            self.sent.add(label)
            try:
                response = self.lib.all._client.modify(operations=[operation], zone_id=CKZoneIDReq(**self.lib.zone_id),
                                                       atomic=atomic)
            except Exception as exc:
                refusal = self.refusal(exc, relation)
                if refusal["code"] not in ALREADY_THERE:
                    self.failed(name, started, exc, **detail, **refusal)
                    continue
                # Stored by an earlier send that reported a failure: this one changed nothing.
                self.found_there.add(label)
                self.step(name, started, True, **detail, **refusal, already_there=True)
            else:
                taken = any(getattr(r, "recordName", None) == relation for r in response.records)
                self.step(name, started, taken, **detail, **({} if taken else {"error": "not acknowledged"}))
                if not taken:
                    continue
            self.joined[label] = name
            return

    def read_back(self, sample: Sample, result: Any, uploaded_ms: int, step: str | None = None) -> Any | None:
        from .records import _asset_to_row

        started = self.clock()
        name = step or f"read_back:{sample.label}"
        try:
            asset = self.lib._hydrate_uploaded_asset(result)
        except Exception as exc:
            self.failed(name, started, exc)
            return None
        if asset is None:
            self.step(name, started, False, indexed=False)
            return None
        row = _asset_to_row(asset, ZONE)
        master = getattr(asset, "master_record", None)  # pyicloud's typed CKRecord
        uti = record_field_value(master, "itemType") if master is not None else None
        expected_name = self.files[sample.label].name
        self.step(name, started, True, indexed=True,
                  item_type=row.item_type, expected_item_type="video" if sample.video else "image",
                  uti=str(uti) if uti else None,
                  dimensions=[row.width, row.height], dimensions_match=(row.width, row.height) == (WIDTH, HEIGHT),
                  date_source=self.date_source(row.capture_epoch_ms, uploaded_ms),
                  expected_date_source="embedded" if sample.embedded_date else "file_mtime",
                  tz_offset_source=self.tz_source(row.tz_offset_sec),
                  is_live_photo=row.is_live_photo, media_kinds=row.media_kinds,
                  duration_ms=row.duration_ms if sample.video else None,
                  filename_kept=row.filename == expected_name,
                  same_asset=row.asset_id == getattr(result, "cplAsset", None))
        return asset

    @staticmethod
    def date_source(observed_ms: int, uploaded_ms: int) -> str:
        """Which date iCloud gave the photo, without saying the date (it may be today's)."""
        if not observed_ms:
            return "none"
        if abs(observed_ms - EMBEDDED_MS) <= 1000:
            return "embedded"
        shift = observed_ms - EMBEDDED_MS
        if abs(shift) <= 14 * 3600 * 1000 and shift % (15 * 60 * 1000) == 0:
            if shift == EMBEDDED_TZ_SEC * 1000:
                return "embedded_read_as_utc"  # the offset ignored, the local time taken as UTC
            if shift == (EMBEDDED_TZ_SEC - _local_offset_sec()) * 1000:
                return "embedded_read_as_uploader_local"
            return "embedded_shifted"
        if abs(observed_ms - MTIME_MS) <= 1000:
            return "file_mtime"
        if abs(observed_ms - uploaded_ms) <= UPLOAD_TIME_WINDOW_MS:
            return "upload_time"
        return "other"

    @staticmethod
    def tz_source(observed_sec: int) -> str:
        """Which time zone offset iCloud kept, without saying the uploader's."""
        if observed_sec == EMBEDDED_TZ_SEC:
            return "embedded"
        if observed_sec == _local_offset_sec():
            return "uploader_local"
        return "zero" if observed_sec == 0 else "other"

    def duplicate(self, label: str) -> None:
        """The same bytes again: iCloud should name the record it already has."""
        first = self.results.get(label)
        if first is None or label not in self.created:
            return
        started = self.clock()
        try:
            again = self.client.upload_file(str(self.files[label]), zone_name=ZONE)
        except Exception as exc:
            sample = next(s for s in SAMPLES if s.label == label)
            found = ({"found_after_error": self.find_upload_after_error(
                sample, label=f"{label}-again", known={first.cplAsset})} if _upload_outcome(exc) == "unclear" else {})
            self.failed(f"duplicate:{label}", started, exc, **found)
            return
        response = getattr(again, "response", None)
        is_dup = bool(getattr(again, "is_duplicate", False))
        same_asset = getattr(again, "cplAsset", None) == first.cplAsset
        if not is_dup and getattr(again, "cplAsset", None) and not same_asset:
            # Stored twice after all: clean that copy up too.
            self.created[f"{label}-again"] = again.cplAsset
            self._name(again.cplAsset, f"{label}-again-asset")
        self.step(f"duplicate:{label}", started, is_dup and same_asset, duplicate=is_dup,
                  status=getattr(response, "status", None), same_asset=same_asset,
                  same_master=getattr(again, "cplMaster", None) == first.cplMaster)

    def live_pair(self, uploaded_ms: int) -> None:
        """Did the HEIC and MOV with one name become one Live Photo?"""
        heic, mov = self.results.get("heic"), self.results.get("mov")
        if heic is None or mov is None:
            return
        sample = next(s for s in SAMPLES if s.label == "heic")
        asset = self.read_back(sample, heic, uploaded_ms, step="read_back:heic_after_mov")
        one_record = getattr(heic, "cplAsset", None) == getattr(mov, "cplAsset", None)
        live = bool(asset is not None and getattr(asset, "is_live_photo", False))
        started = self.clock()
        self.step("live_pair", started, True, pairing="one_live_photo" if (one_record or live) else "two_items",
                  same_asset=one_record, heic_is_live_photo=live)

    def album_members(self, *labels: str) -> None:
        """Do the photos show up in the album, by record and in the album's listing?"""
        # A refused add may be stored anyway; one never sent (no read-back) isn't worth the wait.
        wanted = {label: self.created[label] for label in labels if label in self.created and label in self.sent}
        if not self.album_id or not wanted:
            return
        for label, asset_id in wanted.items():
            started = self.clock()
            relation = f"{asset_id}-IN-{self.album_id}"
            self._name(relation, f"{label}-relation")
            try:
                lookup = self.client.lookup(record_names=[relation], zone_id=CKZoneIDReq(**self.lib.zone_id))
                found = any(getattr(r, "recordName", None) == relation
                            and getattr(r, "recordType", None) == "CPLContainerRelation" for r in lookup.records)
            except Exception as exc:
                self.failed(f"album_relation_record:{label}", started, exc)
            else:
                self.step(f"album_relation_record:{label}", started, found)

        started = self.clock()
        missing = dict(wanted)
        album: Any = None

        def listed() -> bool:
            nonlocal album
            if album is None:  # once: this lists every album of the owner's
                record = self.album_records().get(self.album_id)
                album = self.lib._convert_record_to_album(record) if record is not None else None
            if album is not None:
                shown = {getattr(a, "id", None) for a in album._get_photos_at(0, DirectionEnum.ASCENDING, 50)}
                for label in [label for label, asset_id in missing.items() if asset_id in shown]:
                    del missing[label]
                    self.step(f"album_member_listed:{label}", started, True, since_upload_ms=self.since_upload_ms(label))
            return not missing

        error: Exception | None = None
        try:
            # Within the run's budget: cleanup comes after this.
            self.poll(listed, max(0.0, min(self.member_poll_timeout, self.deadline - self.clock())))
        except Exception as exc:
            error = exc
        for label in missing:
            if error is None:
                self.step(f"album_member_listed:{label}", started, False, since_upload_ms=self.since_upload_ms(label))
            else:
                self.failed(f"album_member_listed:{label}", started, error)

    def album_indexes(self) -> None:
        """What each of iCloud's album indexes holds of the probe's own album, as counts by record
        type: whether a photo the listing lacks is in none of them, or only in some (#303). Also
        iCloud's word on whether it has finished indexing the library (FINISHED, FAILED, ...)."""
        if not self.album_id or not self.joined:
            return
        started = self.clock()
        record = self.album_records().get(self.album_id)
        album = self.lib._convert_record_to_album(record) if record is not None else None
        zone = CKZoneIDReq(**self.lib.zone_id)
        states = self.client.query(query=check_indexing_state_query(), zone_id=zone, results_limit=1).records
        found: dict[str, Any] = {"indexing_state": record_field_value(states[0], "state") if states else None,
                                 "count": album._get_len() if album is not None else None}
        for name, index in (("by_date", ListTypeEnum.CONTAINER_ASSET_DATE), ("by_position", ListTypeEnum.CONTAINER_POSITION)):
            query = list_query(list_type=index, direction=DirectionEnum.ASCENDING, offset=0,
                               extra_filters=[parent_filter(self.album_id)])
            response = self.client.query(query=query, zone_id=zone, results_limit=100)
            found[name] = dict(Counter(str(getattr(r, "recordType", None)) for r in response.records))
        self.step("album_indexes", started, True, joined=len(self.joined), **found)

    def photos_fields(self) -> None:
        """The fields of the probe's relation, album and photo beside those of album members Photos
        wrote (#303). Read-only, and only field names and types: the records are the owner's."""
        if not self.album_id or not self.joined:
            return
        started = self.clock()
        try:
            ours = [(self.created[label], self.album_id) for label in self.joined]
            theirs = self.owner_members()
            kinds = {}
            for kind, name in (("relation", lambda asset_id, album_id: f"{asset_id}-IN-{album_id}"),
                               ("album", lambda asset_id, album_id: album_id),
                               ("asset", lambda asset_id, album_id: asset_id)):
                kinds[kind] = _compare_fields(self.fields_of({name(*m) for m in ours}),
                                              self.fields_of({name(*m) for m in theirs}))
        except Exception as exc:
            # Not through failed(): the message may hold a record name of the owner's.
            self.trace("photos_fields", exc)
            self.step("photos_fields", started, False, error=type(exc).__name__)
            if _is_fatal(exc):
                raise ProbeStop(f"photos_fields: {type(exc).__name__}") from None
            return
        self.step("photos_fields", started, bool(theirs), **kinds)

    def owner_members(self) -> list[tuple[str, str]]:
        """A few (asset, album) pairs from the owner's own albums, as their listings show them."""
        members: list[tuple[str, str]] = []
        listed = 0
        for album_id, record in self.album_records().items():
            if album_id == self.album_id or record_field_value(record, "albumType") not in (None, AlbumTypeEnum.ALBUM.value):
                continue
            album = self.lib._convert_record_to_album(record)
            photos = list(album._get_photos_at(0, DirectionEnum.ASCENDING, 5)) if album is not None else []
            members += [(photo.id, album_id) for photo in photos]
            listed += 1
            if len(members) >= SAMPLE_MEMBERS or listed >= SAMPLE_ALBUMS:
                break
        return members[:SAMPLE_MEMBERS]

    def fields_of(self, names: set[str]) -> list[set[str]]:
        """Each stored record's fields, as ``name:TYPE``, and which CloudKit properties it has."""
        if not names:
            return []
        lookup = self.client.lookup(record_names=sorted(names), zone_id=CKZoneIDReq(**self.lib.zone_id))
        return [{f"{name}:{getattr(record.fields.get_field(name), 'type', None)}" for name in record.fields}
                | {f"({name})" for name in record.model_fields_set}
                for record in lookup.records if getattr(record, "fields", None) is not None]

    # --- cleanup -------------------------------------------------------------------------

    def _file_name(self, label: str) -> str:
        """The uploaded file a tracked label stands for, as the owner finds it in Photos."""
        base = label.removesuffix("-again")
        name = self.files[base].name if base in self.files else label
        return f"{name} (the second copy)" if base != label else name

    def cleanup(self) -> dict[str, Any]:
        """Move this run's photos to Recently Deleted and delete its album. Never anything else."""
        from .writes import update_assets

        left: list[str] = []
        seen: set[str] = set()
        for label, asset_id in list(self.created.items()):
            if asset_id in seen:
                continue  # the same record under another label: deleted once
            seen.add(asset_id)
            started = self.clock()
            try:
                failed = update_assets(self.lib, [asset_id], "isDeleted", 1, on_done=lambda _: None)
                if failed:
                    raise ValueError(f"iCloud didn't delete it: {failed[asset_id]}")
            except Exception as exc:
                self.step(f"cleanup:delete:{label}", started, False, error=self.scrub(exc))
                left.append(label)
                continue
            self.step(f"cleanup:delete:{label}", started, True)
        names = ", ".join(self._file_name(lbl) for lbl in left)
        if left:
            self.manual.append(f"Delete these photos by hand (in Photos or on icloud.com): {names}.")
        album_deleted = self.delete_album()
        return {
            "assets_created": len(set(self.created.values())),
            "assets_moved_to_recently_deleted": len(set(self.created.values())) - len(left),
            "assets_left": left,
            "album_created": self.album_id is not None,
            "album_deleted": album_deleted,
            "manual": self.manual,
        }

    def album_record(self) -> Any | None:
        """The probe's album by its record name: a lookup, never behind like the listing.

        None only when iCloud says the album is gone; any other answer raises, so cleanup
        never takes a busy or incomplete reply for a deleted album.
        """
        lookup = self.client.lookup(record_names=[self.album_id], zone_id=CKZoneIDReq(**self.lib.zone_id))
        for record in lookup.records:
            if getattr(record, "recordName", None) != self.album_id:
                continue
            code = getattr(record, "serverErrorCode", None)
            if code == "NOT_FOUND" or getattr(record, "deleted", False) is True:
                return None
            if code:
                raise RuntimeError(f"iCloud answered {code} for the album")
            if getattr(record, "recordType", None) == "CPLAlbum":
                return record
        raise RuntimeError("iCloud's reply didn't include the album")

    def delete_album(self) -> bool | None:
        """Delete the probe's own album, found by its id and title. pyicloud can; Chitra can't yet."""
        if self.album_id is None:
            return None
        started = self.clock()
        manual = f"Delete the album “{self.album_title}” by hand (in Photos or on icloud.com)."
        try:
            record = self.album_record()
            album = self.lib._convert_record_to_album(record) if record is not None else None
            if album is None or getattr(album, "name", None) != self.album_title:
                # Already gone, or not the album the probe made: never delete anything else.
                gone = record is None or bool(record_field_value(record, "isDeleted"))
                self.step("cleanup:album", started, gone, error=None if gone else "album changed; left alone")
                if not gone:
                    self.manual.append(manual)
                return gone
            if not album.delete():
                raise RuntimeError("iCloud did not acknowledge the album deletion")
            gone = self.poll(lambda: not self._album_live(self.album_record()))
        except Exception as exc:
            self.step("cleanup:album", started, False, error=self.scrub(exc))
            self.manual.append(manual)
            return False
        self.step("cleanup:album", started, gone)
        if not gone:
            self.manual.append(manual)
        return gone

    # --- run -----------------------------------------------------------------------------

    def run(self) -> dict[str, Any]:
        stopped = None
        cleanup: dict[str, Any] = {}
        try:
            self.preflight()
            self.guarded("album_create", self.create_album)
            uploaded_at: dict[str, int] = {}
            for sample in SAMPLES:
                if self.clock() > self.deadline:
                    raise ProbeStop("out of time")
                uploaded_at[sample.label] = self.wall_ms()
                result = self.guarded(f"upload:{sample.label}", self.upload, sample)
                if result is None or getattr(result, "is_duplicate", False):
                    continue
                if sample.label == "jpeg":
                    self.guarded("album_add:jpeg:before_read_back", self.send_relation, "jpeg",
                                 ":before_read_back", (ALBUM_ADD_AS_QUEUE,))
                asset = self.guarded(f"read_back:{sample.label}", self.read_back, sample, result,
                                     uploaded_at[sample.label])
                if sample.label == "jpeg":
                    self.guarded("album_add:jpeg", self.add_to_album, "jpeg", asset)
                    self.guarded("album_add:jpeg:after_read_back", self.send_relation, "jpeg",
                                 ":after_read_back", ALBUM_ADD_VARIANTS)
                    self.guarded("duplicate:jpeg", self.duplicate, "jpeg")
                elif sample.label == QUEUE_ORDER_LABEL:
                    self.guarded(f"album_add:{sample.label}", self.add_to_album, sample.label, asset)
            self.guarded("live_pair", self.live_pair, uploaded_at.get("heic", 0))
            # After every other upload: the queue's request, once more.
            self.guarded("album_add:jpeg:end_of_run", self.send_relation, "jpeg", ":end_of_run",
                         (ALBUM_ADD_AS_QUEUE,))
            self.guarded("album_members", self.album_members, "jpeg", QUEUE_ORDER_LABEL)
            self.guarded("album_indexes", self.album_indexes)
            self.guarded("photos_fields", self.photos_fields)
        except ProbeStop as exc:
            stopped = str(exc)
            self.log(f"Stopped: {stopped}")
        except Exception as exc:  # a bug here must still clean up
            stopped = self.scrub(exc)
            self.trace("run", exc)
            self.log(f"Stopped: {stopped}")
        finally:
            cleanup = self.cleanup()
        return self.report(stopped, cleanup)

    def report(self, stopped: str | None, cleanup: dict[str, Any]) -> dict[str, Any]:
        uploads = {e["step"].split(":", 1)[1]: e for e in self.steps if e["step"].startswith("upload:")}
        formats: dict[str, str] = {}
        for sample in SAMPLES:
            entry = uploads.get(sample.label)
            ext = sample.name.rsplit(".", 1)[1].lower()
            if entry is None:
                formats[ext] = "not_run"
            elif entry.get("accepted"):
                formats[ext] = "accepted"
            elif entry.get("duplicate"):
                formats[ext] = "duplicate"
            elif entry.get("found_after_error"):
                formats[ext] = "accepted"  # stored, though the upload reported an error
            elif entry.get("outcome") == "refused":
                formats[ext] = "rejected"
            else:
                formats[ext] = "unclear"  # no answer about the file: not a verdict on the format
        formats.update({ext: "not_tested" for ext in NOT_TESTED_FORMATS})
        clean = (cleanup.get("assets_left") == [] and cleanup.get("album_deleted") is not False
                 and not cleanup.get("manual"))
        return {
            "probe": "uploads",
            "issue": 235,
            "nonce": self.nonce,
            "album_title": self.album_title,
            "files": [{"label": s.label, "name": self.files[s.label].name,
                       "bytes": self.files[s.label].stat().st_size} for s in SAMPLES if s.label in self.files],
            "expected": {"embedded_local_time": EMBEDDED_LOCAL, "embedded_offset": EMBEDDED_OFFSET,
                         "file_mtime_utc": dt.datetime.fromtimestamp(MTIME_MS / 1000, dt.timezone.utc).isoformat(),
                         "dimensions": [WIDTH, HEIGHT]},
            "formats": formats,
            # Each album add the probe sent, in order, and the one that stored the relation (#274).
            # If a send found it already stored, an earlier send that reported a failure stored it,
            # and which one can't be told: joined_by is then None.
            # joined_by is about the JPEG; the other photo is only added as the queue adds it.
            "album_add": {"joined_by": None if "jpeg" in self.found_there else self.joined.get("jpeg"),
                          "found_already_there": "jpeg" in self.found_there,
                          "attempts": [{k: e[k] for k in ("step", "ok", "ms", "since_upload_ms", "code", "reason",
                                                          "status", "busy", "already_there") if k in e}
                                       for e in self.steps if e["step"].startswith("album_add:")]},
            "steps": self.steps,
            "stopped": stopped,
            "cleanup": cleanup,
            # Every step's expectation (a rejected format, a slow index) is a finding, not a
            # failed run: ok means the probe ran to the end and left the library as it found it.
            "expectations_met": all(e["ok"] for e in self.steps),
            "ok": stopped is None and clean,
        }


def _compare_fields(ours: list[set[str]], photos: list[set[str]]) -> dict[str, Any]:
    """Fields both sides have, and those only one has, with how many of its records have them."""
    def counted(records: list[set[str]], other: Iterable[set[str]]) -> dict[str, str]:
        counts = Counter(name for record in records for name in record)
        return {name: f"{n}/{len(records)}" for name, n in sorted(counts.items()) if name not in set().union(*other)}
    return {"ours": len(ours), "photos": len(photos), "both": sorted(set().union(*ours) & set().union(*photos)),
            "only_ours": counted(ours, photos), "only_photos": counted(photos, ours)}


# --- Session and entry point ---------------------------------------------------------------

def open_library(session_dir: Path, *, service_factory: Callable[..., Any] | None = None,
                 load_apple_id: Callable[[Path], str | None] | None = None) -> Any:
    """The Personal library through the cached session: never signs in, never prompts."""
    from pyicloud import PyiCloudService

    from .probe import _discover_libraries, load_saved_apple_id, reuse_cached_session

    apple_id = (load_apple_id or load_saved_apple_id)(session_dir)
    if not apple_id:
        raise ProbeStop("No saved Apple ID. Sign in with Chitra first.")
    api = (service_factory or PyiCloudService)(apple_id, password=None, cookie_directory=str(session_dir),
                                               authenticate=False)
    if not reuse_cached_session(api):
        raise ProbeStop("No valid cached iCloud session. Sign in with Chitra first.")
    for lib in _discover_libraries(api.photos).values():
        if (getattr(lib, "zone_id", None) or {}).get("zoneName") == ZONE:
            return lib
    raise ProbeStop("The Personal library (PrimarySync) was not found.")


def summary(report: dict[str, Any]) -> dict[str, Any]:
    """The few lines bin/qa prints: no record contents at all."""
    return {"ok": report["ok"], "stopped": report["stopped"], "formats": report["formats"],
            "expectations_met": report.get("expectations_met", False),
            "album_add": report.get("album_add"),
            "album_listing": [e for e in report["steps"]
                              if e["step"].startswith(("album_member_listed", "album_indexes", "photos_fields"))],
            "failed_steps": [e["step"] for e in report["steps"] if not e["ok"]],
            "cleanup": report["cleanup"]}


def main(argv: list[str] | None = None, *, env: dict[str, str] | None = None,
         open_library_fn: Callable[[Path], Any] | None = None) -> int:
    from .probe import default_session_dir

    parser = argparse.ArgumentParser(prog="python -m chitra_sync.upload_probe", description=__doc__.split("\n\n")[0])
    parser.add_argument(OPT_IN_FLAG, dest="opted_in", action="store_true",
                        help="Upload synthetic files to the signed-in iCloud library, then delete them")
    parser.add_argument("--report", type=Path, required=True, help="Where to write the JSON report (new file)")
    parser.add_argument("--media", type=Path, default=REPO_MEDIA_DIR, help="The synthetic fixture files")
    parser.add_argument("--session-dir", type=Path, default=None, help="The cached iCloud session")
    args = parser.parse_args(argv)
    reason = refusal(args.opted_in, dict(os.environ) if env is None else env)
    if reason:
        print(reason, file=sys.stderr)
        return 2
    missing = [s.fixture for s in SAMPLES if not (args.media / s.fixture).is_file()]
    if missing:
        print(f"Missing probe fixtures in {args.media}: {', '.join(missing)}", file=sys.stderr)
        return 2

    real_err = sys.stderr
    sys.stderr = RedactingTextIO(real_err)  # pyicloud's own logging included
    try:
        nonce = secrets.token_hex(4)
        with tempfile.TemporaryDirectory(prefix="chitra-upload-probe-") as work:
            files = prepare_files(args.media, Path(work), nonce)
            try:
                lib = (open_library_fn or open_library)(args.session_dir or default_session_dir())
            except ProbeStop as exc:
                report = {"probe": "uploads", "issue": 235, "nonce": nonce, "ok": False, "stopped": str(exc),
                          "formats": {}, "steps": [], "cleanup": {"assets_created": 0, "album_created": False,
                                                                  "manual": []}}
            except Exception as exc:
                report = {"probe": "uploads", "issue": 235, "nonce": nonce, "ok": False,
                          "stopped": redact_text(f"{type(exc).__name__}: {exc}")[:300],
                          "formats": {}, "steps": [], "cleanup": {"assets_created": 0, "album_created": False,
                                                                  "manual": []}}
            else:
                report = UploadProbe(lib, files, nonce).run()
        with os.fdopen(os.open(args.report, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "w") as out:
            json.dump(report, out, indent=2)
            out.write("\n")
        print(json.dumps(summary(report), indent=2))
        return 0 if report["ok"] else 1
    finally:
        sys.stderr.flush()
        sys.stderr = real_err


if __name__ == "__main__":
    raise SystemExit(main())
