#!/usr/bin/env python3
"""Build a disposable CC0 showcase catalog and capture deterministic QA / PR / docs screenshots."""
from __future__ import annotations

import argparse
from contextlib import closing
from datetime import datetime
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import sqlite3
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
SHARED_ZONE = "SharedSync-CC0-SHOWCASE-0001"

# The photo that is a burst (#29): near the top of the grid, and not one another preset is about.
BURST_PHOTO = "012-autumn-maple-pebbles"
BURST_FRAMES = 10
# Where each other frame is cut from the photo, as a camera moving a little. Multiples of 16, which
# jpegtran can cut without decoding.
BURST_CROPS = ((0, 0), (16, 0), (16, 16), (32, 16), (48, 16), (48, 32), (64, 32), (64, 48), (48, 48))

# Omarchy's Catppuccin and Catppuccin Latte palettes, as it ships them, so dark/light
# PR and documentation screenshots are deterministic across machines and CI.
THEME_PALETTES: dict[str, str] = {
    "dark": """mode = "dark"
accent = "#89b4fa"
selection = "#45475a"
muted = "#585b70"
background = "#1e1e2e"
dark_background = "#161622"
darker_background = "#101019"
lighter_background = "#313244"
foreground = "#cdd6f4"
dark_foreground = "#6c7086"
light_foreground = "#bac2de"
bright_foreground = "#cdd6f4"
red = "#f38ba8"
yellow = "#f9e2af"
orange = "#fab387"
green = "#a6e3a1"
cyan = "#94e2d5"
blue = "#89b4fa"
magenta = "#f5c2e7"
""",
    "light": """mode = "light"
accent = "#1e66f5"
selection = "#ccd0da"
muted = "#acb0be"
background = "#eff1f5"
dark_background = "#e6e9ef"
darker_background = "#dce0e8"
lighter_background = "#ffffff"
foreground = "#4c4f69"
dark_foreground = "#6c6f85"
light_foreground = "#5c5f77"
bright_foreground = "#4c4f69"
red = "#d20f39"
yellow = "#df8e1d"
orange = "#fe640b"
green = "#40a02b"
cyan = "#179299"
blue = "#1e66f5"
magenta = "#ea76cb"
""",
}

VIEW_PRESETS: dict[str, dict] = {
    "grid": {"keys": "", "delay_ms": 1400, "info_open": False},
    "days": {"keys": "3", "delay_ms": 1400, "info_open": False},
    "months": {"keys": "2", "delay_ms": 1600, "info_open": False, "covers": True},
    "years": {"keys": "1", "delay_ms": 1600, "info_open": False, "covers": True},
    "viewer": {"keys": "Return", "delay_ms": 1500, "info_open": False},
    # The viewer on the burst: capture_shot steps to it first (burst_keys).
    "burst": {"keys": "Return", "delay_ms": 1800, "info_open": False, "burst": True},
    "bursts": {"keys": "", "delay_ms": 1400, "info_open": False, "view": "bursts"},
    "info": {"keys": "Return", "delay_ms": 1700, "info_open": True, "people": True, "details": True},
    "map": {"keys": "P", "delay_ms": 1800, "info_open": False, "covers": True},
    "deletions": {"keys": "", "delay_ms": 1400, "info_open": False, "held_deletions": 12},
    "diagnostics": {"keys": "D", "delay_ms": 1200, "info_open": False},
    "shortcuts": {"keys": "?", "delay_ms": 1200, "info_open": False},
    # A sidebar view no key opens: "view" names it, and the library gets photos to show there.
    "deleted": {"keys": "", "delay_ms": 1400, "info_open": False, "view": "deleted", "recently_deleted": True},
    # Popups no key opens: "open" is the objectName.
    "icloud-menu": {"keys": "", "delay_ms": 1400, "info_open": False, "open": "syncDetailsPopup"},
    "app-menu": {"keys": "", "delay_ms": 1400, "info_open": False, "open": "applicationMenu"},
    "preferences": {"keys": "", "delay_ms": 1400, "info_open": False, "open": "preferencesDialog", "reader": "off"},
    # Its Search section, with best matches checked (#994): while the model for it downloads, and once it is there, and when it couldn't be had.
    "preferences-downloading": {"keys": "Ctrl+, Down Down", "delay_ms": 2600, "info_open": False, "reader": "downloading"},
    "preferences-ready": {"keys": "Ctrl+, Down Down", "delay_ms": 2600, "info_open": False, "reader": "ready"},
    "preferences-failed": {"keys": "Ctrl+, Down Down", "delay_ms": 2600, "info_open": False, "reader": "failed"},
    "sign-out": {"keys": "", "delay_ms": 1400, "info_open": False, "open": "signOutDialog"},
    "delete-album": {"keys": "", "delay_ms": 1400, "info_open": False, "open": "deleteAlbumDialog",
                     "open_with": {"albumTitle": "Nordic Coast"}},
    "rename-album": {"keys": "", "delay_ms": 1400, "info_open": False, "open": "renameAlbumDialog",
                     "open_with": {"albumTitle": "Nordic Coast"}},
    # Searches: "found" is what the index holds for them (stage_search), by number in the manifest;
    # without it there is no index yet.
    # "search" is in the README: "found" is what the real model finds for it (`chitra index`, then
    # `chitra search --text … --min-score 0.09` on this library).
    "search": {"keys": "", "delay_ms": 1800, "info_open": False, "search": "boats on a canal",
               "found": (54, 59, 61, 57, 7, 56, 2, 58, 60)},
    # The same while it runs: the worker keeps its answer.
    "search-running": {"keys": "Return", "delay_ms": 2600, "info_open": False, "type": "sunset by the sea",
                       "held": (74, 65, 71)},
    # Typed and not entered: how it is read.
    "search-typing": {"keys": "", "delay_ms": 1800, "info_open": False, "type": "eleanor garden japan 2024", "people": True},
    # The shelf under the field while it is in use (a space typed opens it), and its date picker (#697).
    "search-shelf": {"keys": "", "delay_ms": 2200, "info_open": False, "type": " ", "people": True},
    "search-dates": {"keys": "", "delay_ms": 2600, "info_open": False, "type": " ", "people": True, "open": "searchDates"},
    "search-person": {"keys": "", "delay_ms": 1800, "info_open": False, "search": "Anna", "found": (32, 83, 4, 97, 96)},
    # Words in quotes (#992), with "texts" as what was read in the photos: three with the phrase, then two with its words
    # apart and two without one of them. In the All layout, where both groups fit.
    "search-partial": {"keys": "4", "delay_ms": 1800, "info_open": False, "search": '"fresh fruit market"', "found": (), "texts": {
        87: "Fresh Fruit Market\nOpen daily", 86: "fresh fruit market", 88: "From the fresh fruit market",
        42: "Market breakfast\nwith fresh fruit", 90: "Fruit of the day\nFresh from the market",
        89: "Fresh coffee\nMarket Street", 41: "Market coffee\nFresh every morning"}},
    # A description whose best matches are checked (#994), "likely" being how likely each photo shows it: three do, and none.
    "search-best": {"keys": "", "delay_ms": 2200, "info_open": False, "search": "mountains at sunset",
                    "found": (17, 98, 30, 1, 34, 100, 4, 96, 97, 99, 35), "likely": {98: 0.97, 1: 0.93, 100: 0.71}},
    "search-unclear": {"keys": "", "delay_ms": 2200, "info_open": False, "search": "a red tractor",
                       "found": (84, 79, 12, 40, 80, 37), "likely": {}},
    # Find Similar Photos (#932), of the newest photo: in its menu, and what it finds.
    "similar-menu": {"keys": "Menu Down Down", "delay_ms": 1400, "info_open": False, "found": (1, 98, 35, 30, 34, 4)},
    "similar": {"keys": "Menu Down Down Return", "delay_ms": 1800, "info_open": False,
                "found": (1, 98, 35, 30, 34, 4, 17, 96, 97, 99, 100, 32, 33, 82, 8, 74)},
    "search-no-index": {"keys": "", "delay_ms": 1800, "info_open": False, "search": "sunset by the sea"},
    # Setting it up: the sheet that asks, and the iCloud menu while it runs ("index": what the worker's
    # status says is here).
    "index-setup": {"keys": "", "delay_ms": 2200, "info_open": False, "search": "sunset by the sea", "open": "indexDialog",
                    "index": {"index": "missing", "missing_bytes": {"model": 755142749, "face_model": 38928940}, "provider": "cuda"}},
    "index-more": {"keys": "", "delay_ms": 2200, "info_open": False, "view": "people", "people": True, "open": "indexDialog",
                   "index": {"index": "ok", "provider": "cuda", "gpu_runtime_downloaded": True,
                             "faces": {"waiting": 7300, "needs_larger": 7300}}},
    "index-progress": {"keys": "", "delay_ms": 2600, "info_open": False, "search": "sunset by the sea",
                       "open": "syncDetailsPopup", "index_runs": True,
                       "index": {"index": "missing", "provider": "cuda"}},
    # The one-time notice when that starts by itself: on a new library, and once the photos here were looked at.
    "index-notice": {"keys": "", "delay_ms": 2600, "info_open": False, "auto_index": True,
                     "index": {"index": "missing", "missing_bytes": {"model": 755142749, "face_model": 38928940}, "provider": "cpu"}},
    "index-notice-total": {"keys": "", "delay_ms": 2600, "info_open": False, "auto_index": True,
                           "index": {"index": "ok", "provider": "cpu", "faces": {"waiting": 22000, "needs_larger": 22000},
                                     "text": {"waiting": 1000, "needs_larger": 1000}}},
    # The same menu during a sync, with an index run and the pass for photo details below it.
    "cloud-activity": {"keys": "", "delay_ms": 2600, "info_open": False, "open": "syncDetailsPopup", "index_runs": True,
                       "index": {"index": "missing", "provider": "cuda"}, "activity": True},
    # People, and the photos of one of them (stage_people).
    "people": {"keys": "", "delay_ms": 1800, "info_open": False, "view": "people", "people": True},
    "people-indexing": {"keys": "", "delay_ms": 2600, "info_open": False, "view": "people", "people": True,
                        "index_runs": True, "index": {"index": "ok", "provider": "cuda", "pending": 12800}},
    "person": {"keys": "", "delay_ms": 1800, "info_open": False, "search": "Eleanor", "people": True,
               "found": (32, 83, 4, 97, 96)},
    # The sheet `chitra propose album` opens, for this many of the newest photos.
    "proposal": {"keys": "", "delay_ms": 2000, "info_open": False, "proposal": 28},
    # Add to Album (A), for three selected photos.
    "album-picker": {"keys": "X Right X Right X A", "delay_ms": 2000, "info_open": False},
    # And its question before posting them to a Shared Album (Weekend Table).
    "album-post": {"keys": "X Right X Right X A W E E K Return", "delay_ms": 2600, "info_open": False},
    # Three photos of an open album ("album": source and title): what Del asks there, the notice once
    # they are out of it, and the question before posts leave a Shared Album, where one isn't the user's.
    "album-delete": {"keys": "X Right X Right X Del", "delay_ms": 1800, "info_open": False,
                     "album": ("icloud", "Nordic Coast")},
    "album-removed": {"keys": "X Right X Right X Del Shift+Tab Return", "delay_ms": 1800, "info_open": False,
                      "album": ("icloud", "Nordic Coast")},
    "post-remove": {"keys": "X Right X Right X Del", "delay_ms": 1800, "info_open": False,
                    "album": ("icloud_shared", "Weekend Table")},
}

# Days until iCloud removes each showcase photo in Recently Deleted; None is a photo iCloud
# gave no date for, which shows no number.
RECENTLY_DELETED_DAYS: tuple[int | None, ...] = (29, 27, 24, 21, 16, 12, 9, None, 5, 3, 2, 1)

ALBUM_FOLDERS: dict[str, str] = {
    "Kyoto & Tokyo": "trips",
    "Nordic Coast": "trips",
    "Swiss Alps": "trips",
    "California Coast": "trips",
}

ALBUM_ORDER: tuple[str, ...] = (
    "Kyoto & Tokyo",
    "Nordic Coast",
    "Swiss Alps",
    "California Coast",
    "European Streets",
    "Nature & Gardens",
    "Everyday Moments",
    "Night & Sky",
)


def build_exif_app1(camera: dict) -> bytes:
    """Build a minimal little-endian TIFF/EXIF APP1 segment matching src/exifreader.cpp."""
    if not camera:
        return b""

    def pack_ifd(entries: list[tuple[int, int, int, bytes]], base_offset: int) -> bytes:
        # Sort by tag ID per TIFF spec.
        entries = sorted(entries, key=lambda item: item[0])
        # Header (2) + entries (12*n) + next IFD offset (4)
        data_offset = base_offset + 2 + 12 * len(entries) + 4
        head = bytearray(struct.pack("<H", len(entries)))
        extra = bytearray()
        for tag, typ, count, raw in entries:
            if len(raw) <= 4:
                head.extend(struct.pack("<HHI", tag, typ, count))
                head.extend(raw.ljust(4, b"\x00"))
            else:
                head.extend(struct.pack("<HHII", tag, typ, count, data_offset + len(extra)))
                extra.extend(raw)
                if len(extra) % 2:
                    extra.append(0)
        head.extend(struct.pack("<I", 0))
        return bytes(head) + bytes(extra)

    def ascii_bytes(text: str) -> bytes:
        return text.encode("utf-8") + b"\x00"

    def rational_bytes(num: int, den: int) -> bytes:
        return struct.pack("<II", max(0, int(num)), max(1, int(den)))

    make_b = ascii_bytes(str(camera.get("make", "")))
    model_b = ascii_bytes(str(camera.get("model", "")))
    lens_b = ascii_bytes(str(camera.get("lens", "")))

    # Build IFD0 first with placeholder ExifIFD offset to measure its exact length.
    ifd0_base = 8  # Right after "II*\0" + offset(8)
    ifd0_stub = [
        (0x010F, 2, len(make_b), make_b),
        (0x0110, 2, len(model_b), model_b),
        (0x8769, 4, 1, struct.pack("<I", 0)),
    ]
    exif_ifd_offset = ifd0_base + len(pack_ifd(ifd0_stub, ifd0_base))
    ifd0_entries = [
        (0x010F, 2, len(make_b), make_b),
        (0x0110, 2, len(model_b), model_b),
        (0x8769, 4, 1, struct.pack("<I", exif_ifd_offset)),
    ]
    ifd0 = pack_ifd(ifd0_entries, ifd0_base)

    shutter = camera.get("shutter", [1, 500])
    f_val = float(camera.get("f", 2.8))
    focal = float(camera.get("focal", 24.0))
    focal35 = int(camera.get("focal35", 24))
    iso = int(camera.get("iso", 100))

    exif_entries = [
        (0x829A, 5, 1, rational_bytes(shutter[0], shutter[1])),
        (0x829D, 5, 1, rational_bytes(round(f_val * 100), 100)),
        (0x8827, 3, 1, struct.pack("<H", iso)),
        (0x920A, 5, 1, rational_bytes(round(focal * 100), 100)),
        (0xA405, 3, 1, struct.pack("<H", focal35)),
        (0xA434, 2, len(lens_b), lens_b),
    ]
    exif_ifd = pack_ifd(exif_entries, exif_ifd_offset)
    tiff = b"II*\x00" + struct.pack("<I", ifd0_base) + ifd0 + exif_ifd
    payload = b"Exif\x00\x00" + tiff
    return b"\xff\xe1" + struct.pack(">H", len(payload) + 2) + payload


def inject_synthetic_exif(jpeg_bytes: bytes, camera: dict) -> bytes:
    """Insert a clean synthetic EXIF APP1 block right after SOI in a stripped JPEG."""
    if not camera or len(jpeg_bytes) < 2 or jpeg_bytes[:2] != b"\xff\xd8":
        return jpeg_bytes
    app1 = build_exif_app1(camera)
    return jpeg_bytes[:2] + app1 + jpeg_bytes[2:]


def _apply_schema(root: Path, db_path: Path) -> None:
    sync_src = str(root / "sync/src")
    if sync_src not in sys.path:
        sys.path.insert(0, sync_src)
    from chitra_sync import schema  # type: ignore

    migrations = schema.load_migrations(root / "share/migrations")
    schema.migrate(db_path, migrations=migrations)


def write_mock_sidecar(path: Path, auth_mode: str = "connected") -> Path:
    """Write a minimal disposable stdio JSON-lines sidecar for showcase & preview sessions."""
    auth_state = {
        "connected": "authenticated",
        "paused": "authenticated",
        "attention": "session_expired",
        "needs_login": "needs_login",
    }.get(auth_mode, "authenticated")
    script = f'''#!/usr/bin/env python3
"""Disposable showcase/preview mock sidecar. Never contacts Apple."""
import hashlib
import json
from pathlib import Path
import shutil
import sqlite3
import sys


def emit(event):
    print(json.dumps(event), flush=True)


def arg_value(flag):
    if flag in sys.argv:
        idx = sys.argv.index(flag)
        if idx + 1 < len(sys.argv):
            return Path(sys.argv[idx + 1])
    return None


db = arg_value("--db")
cache_root = arg_value("--cache-dir") or arg_value("--cache")
auth_state = {auth_state!r}
can_write = False


def resolve_fetch(raw_id, tier):
    if "|" in str(raw_id):
        source_id, asset_id = str(raw_id).split("|", 1)
    else:
        source_id, asset_id = None, str(raw_id)
    if auth_state != "authenticated" or db is None or cache_root is None:
        return (source_id or "icloud", asset_id, None)
    with sqlite3.connect(db) as conn:
        if source_id is not None:
            row = conn.execute(
                "SELECT a.source_id, m.item_type, m.thumb_checksum FROM assets a "
                "JOIN masters m ON m.source_id=a.source_id AND m.master_id=a.master_id "
                "WHERE a.source_id=? AND a.asset_id=?",
                (source_id, asset_id),
            ).fetchone()
        else:
            row = conn.execute(
                "SELECT a.source_id, m.item_type, m.thumb_checksum FROM assets a "
                "JOIN masters m ON m.source_id=a.source_id AND m.master_id=a.master_id "
                "WHERE a.asset_id=? ORDER BY CASE a.source_id WHEN 'icloud' THEN 0 ELSE 1 END LIMIT 1",
                (asset_id,),
            ).fetchone()
        if not row:
            return (source_id or "icloud", asset_id, None)
        resolved_source, item_type, thumb_ck = row
        composite = f"{{resolved_source}}|{{asset_id}}"

        def lookup(cache_key, lookup_tier):
            hit = conn.execute(
                "SELECT rel_path FROM cache_entries WHERE cache_key=? AND tier=?",
                (cache_key, lookup_tier),
            ).fetchone()
            if hit and (cache_root / hit[0]).is_file():
                return hit[0]
            return None

        if tier == "thumb":
            rel = lookup(thumb_ck, "thumb")
            return (resolved_source, asset_id, (thumb_ck, rel) if rel else None)
        if tier == "preview_source":
            rel = lookup(thumb_ck, "thumb")
            if not rel:
                return (resolved_source, asset_id, None)
            digest = hashlib.sha256(thumb_ck.encode("utf-8")).hexdigest()
            dst_rel = f"preview-sources/{{digest[:2]}}/{{digest[2:4]}}/{{digest}}.jpg"
            dst = cache_root / dst_rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(cache_root / rel, dst)
            return (resolved_source, asset_id, (thumb_ck, dst_rel))
        if tier == "display":
            rel = lookup(composite, "display")
            return (resolved_source, asset_id, (composite, rel) if rel else None)
        if tier == "video":
            rel = lookup(composite, "video")
            return (resolved_source, asset_id, (composite, rel) if rel else None)
        if tier == "original":
            existing = lookup(composite, "original")
            if existing:
                return (resolved_source, asset_id, (composite, existing))
            src_rel = lookup(composite, "video") if item_type == "video" else lookup(composite, "display")
            if not src_rel:
                return (resolved_source, asset_id, None)
            ext = Path(src_rel).suffix or ".jpg"
            dst_rel = f"originals/cc0/{{asset_id}}{{ext}}"
            dst = cache_root / dst_rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            if not dst.is_file():
                shutil.copyfile(cache_root / src_rel, dst)
            return (resolved_source, asset_id, (composite, dst_rel))
    return (source_id or "icloud", asset_id, None)


def announce_held():
    """The mass-delete guard's banner, for the photos the profile marks as held."""
    if db is not None:
        with sqlite3.connect(db) as conn:
            count = conn.execute("SELECT COUNT(*) FROM pending_deletions").fetchone()[0]
        emit({{"event": "deletions_held", "count": count, "revision": 1, "notify": count > 0}})


# A working session's log, as long as the real sidecar's gets: Diagnostics shows it.
for rank in range(1200, 13200, 200):
    print(f"Crawl gap in PrimarySync at rank {{rank}}; rewinding 200", file=sys.stderr)
print("Batch resolve failed for PrimarySync: HTTPSConnectionPool(host='ckdatabasews.example.invalid', port=443): "
      "Max retries exceeded with url: /database/1/com.apple.photos.cloud/production/private/records/lookup "
      "(Caused by ConnectTimeoutError('Connection timed out. (connect timeout=30)'))", file=sys.stderr)
print("Media type backfill stored 100 item(s) in PrimarySync", file=sys.stderr, flush=True)

for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    message = json.loads(line)
    cmd = message.get("cmd")
    if cmd == "hello":
        can_write = message.get("icloud_writes") is True
        emit({{"event": "hello", "id": message["id"], "protocol": 14, "ok": True}})
        announce_held()
    elif cmd == "auth_resume":
        emit({{"event": "auth_state", "state": auth_state, "apple_id": "you@example.com"}})
        allowed = can_write and auth_state == "authenticated"
        emit({{"event": "capabilities", "canFavorite": allowed, "canDelete": allowed, "canAlbums": allowed,
               "canSharedAlbums": allowed}})
    elif cmd in ("sync", "sync_start"):
        if auth_state == "authenticated":
            activity = Path(__file__).with_name("activity").exists()
            emit({{"event": "sync_progress", "zone": "PrimarySync", "synced": 0, "total": 0, "phase": "albums" if activity else "idle"}})
            if not activity:
                emit({{"event": "sync_outcome", "ok": True}})
            if activity:
                emit({{"event": "background_progress", "phase": "details", "done": 21400, "total": 67000}})
    elif cmd == "fetch_assets":
        tier = str(message.get("tier", ""))
        for raw_id in message.get("asset_ids") or []:
            source_id, asset_id, resolved = resolve_fetch(raw_id, tier)
            if resolved:
                cache_key, rel_path = resolved
                emit({{
                    "event": "asset_ready",
                    "source_id": source_id,
                    "asset_id": asset_id,
                    "tier": tier,
                    "cache_key": cache_key,
                    "rel_path": rel_path,
                }})
            else:
                emit({{
                    "event": "asset_failed",
                    "source_id": source_id,
                    "asset_id": asset_id,
                    "tier": tier,
                    "reason": "Not cached in local showcase library",
                }})
    elif cmd in ("set_favorite", "delete_asset"):
        ok = can_write and auth_state == "authenticated" and db is not None and message.get("source_id") == "icloud"
        done = message["asset_ids"] if ok else []
        favorite = {{"favorite": message["favorite"]}} if cmd == "set_favorite" else {{}}
        if ok:
            change = f"is_favorite={{int(message['favorite'])}}" if favorite else "is_deleted=1, in_recently_deleted=1"
            with sqlite3.connect(db) as conn:
                conn.executemany(f"UPDATE assets SET {{change}} WHERE source_id='icloud' AND asset_id=?",
                                 [(asset_id,) for asset_id in done])
        emit({{
            "event": "favorite_result" if favorite else "delete_result",
            "id": message["id"],
            "source_id": message["source_id"],
            **favorite,
            "ok": ok,
            "done": done,
            "failed": [] if ok else [{{"asset_id": i, "code": "refused"}} for i in message["asset_ids"]],
        }})
    elif cmd == "album_add":
        ok = can_write and auth_state == "authenticated" and db is not None
        album_id, added = message["album_id"], message["asset_ids"] if ok else []
        if ok:
            with sqlite3.connect(db) as conn:
                conn.executemany("INSERT OR IGNORE INTO album_assets (source_id, album_id, asset_id, position) "
                                 "VALUES ('icloud', ?, ?, 0)", [(album_id, asset_id) for asset_id in added])
                conn.execute("UPDATE albums SET item_count=(SELECT COUNT(*) FROM album_assets a WHERE "
                             "a.source_id=albums.source_id AND a.album_id=albums.album_id) WHERE album_id=?", (album_id,))
            emit({{"event": "albums_updated"}})
        emit({{"event": "album_added", "id": message["id"], "album_id": album_id, "ok": ok, "added": added,
              "failed": [] if ok else [{{"asset_id": i, "code": "refused"}} for i in message["asset_ids"]]}})
    elif cmd in ("album_remove", "shared_album_remove"):
        shared, ids = cmd == "shared_album_remove", message["asset_ids"]
        ok = can_write and auth_state == "authenticated" and db is not None
        if ok:
            source_id = "icloud_shared" if shared else "icloud"
            with sqlite3.connect(db) as conn:
                conn.executemany("DELETE FROM album_assets WHERE source_id=? AND album_id=? AND asset_id=?",
                                 [(source_id, message["album_id"], asset_id) for asset_id in ids])
                conn.execute("UPDATE albums SET item_count=(SELECT COUNT(*) FROM album_assets a WHERE "
                             "a.source_id=albums.source_id AND a.album_id=albums.album_id) "
                             "WHERE source_id=? AND album_id=?", (source_id, message["album_id"]))
            emit({{"event": "albums_updated"}})
        emit({{"event": "shared_album_removed" if shared else "album_removed", "id": message["id"],
              "album_id": message["album_id"], "ok": ok, "removed": ids if ok else [],
              "failed": [] if ok else [{{"asset_id": i, "code": "refused"}} for i in ids]}})
    elif cmd == "shared_album_add":
        ids = message["asset_ids"]
        reply = {{"id": message["id"], "album_id": message["album_id"]}}
        for done in range(len(ids) + 1):
            emit({{"event": "shared_album_progress", **reply, "done": done, "total": len(ids)}})
        emit({{"event": "shared_album_added", **reply, "ok": True, "added": ids, "failed": []}})
    elif cmd == "deletions_apply" and db is not None:
        with sqlite3.connect(db) as conn:
            count = conn.execute("UPDATE assets SET is_deleted=1 WHERE asset_id IN "
                                 "(SELECT asset_id FROM pending_deletions)").rowcount
            conn.execute("DELETE FROM pending_deletions")
        emit({{"event": "catalog_batch", "inserted": 0, "updated": 0, "deleted": count}})
        announce_held()
    elif cmd == "sign_out":
        auth_state = "needs_login"
        can_write = False
        if message.get("remove_library") and db is not None:  # rows only: the profile is disposable
            emit({{"event": "auth_state", "state": "clearing_library"}})
            with sqlite3.connect(db) as conn:
                for table in ("upload_queue", "assets", "masters", "albums"):
                    conn.execute("DELETE FROM " + table)
            emit({{"event": "library_cleared"}})
        emit({{"event": "auth_state", "state": "needs_login"}})
        emit({{"event": "capabilities", "canFavorite": False, "canDelete": False}})
    elif cmd == "shutdown":
        emit({{"event": "shutdown", "id": message.get("id", 0), "ok": True}})
        break
'''
    path.write_text(script)
    path.chmod(0o755)
    return path


def _write_theme(session: Path, theme: str) -> None:
    target = session / "home/.local/state/omarchy/current/theme/colors.toml"
    target.parent.mkdir(parents=True, exist_ok=True)
    if theme == "host":
        host_file = Path.home() / ".local/state/omarchy/current/theme/colors.toml"
        if host_file.is_file():
            shutil.copyfile(host_file, target)
            return
        theme = "dark"
    target.write_text(THEME_PALETTES[theme])


def _write_language(session: Path, lang: str) -> None:
    target = session / "home/.config/omarchy/language"
    target.parent.mkdir(parents=True, exist_ok=True)
    if lang == "host":
        host_file = Path.home() / ".config/omarchy/language"
        if host_file.is_file():
            shutil.copyfile(host_file, target)
            return
        lang = "en"
    target.write_text(lang + "\n")


def _media_kinds(entry: dict) -> int:
    """assets.media_kinds as sync would store it (bits in docs/architecture.md): the pack's
    videos and Live Photos, and its one wide panorama."""
    kind = entry["kind"]
    wide = kind == "photo" and entry["width"] >= 2 * entry["height"]
    return (1 if kind == "video" else 0) | (2 if kind == "live" else 0) | (8 if wide else 0)


def _asset_filename(idx: int, entry: dict) -> str:
    cam_make = entry.get("camera", {}).get("make", "")
    kind = entry.get("kind", "photo")
    num = 4800 + idx
    if kind == "video":
        return f"IMG_{num}.MOV"
    if kind == "live":
        return f"IMG_{num}.HEIC"
    if cam_make == "FUJIFILM":
        return f"DSCF{2100 + idx}.JPG"
    if cam_make == "SONY":
        return f"DSC0{3200 + idx}.JPG"
    if "Leica" in cam_make:
        return f"L100{1400 + idx}.JPG"
    return f"IMG_{num}.HEIC"


def add_burst(db: sqlite3.Connection, asset_id: str, source: Path, camera: dict, frames: int) -> list[tuple]:
    """Make the photo ``asset_id`` the top of a burst of ``frames``, the others cropped from its file
    ``source`` and folded under it as sync folds them. Returns (asset_id, thumb_checksum,
    original_checksum, thumbnail, display image) of each added frame, whose files and cache entries
    are the caller's to write. None, and no burst, without jpegtran (libjpeg-turbo's, which not every
    distribution installs with the library): only the burst itself needs it."""
    if not shutil.which("jpegtran"):
        return []
    master_id, filename, width, height, thumb_ck, orig_ck, capture_ms = db.execute(
        "SELECT a.master_id, m.filename, m.width, m.height, m.thumb_checksum, m.original_checksum, a.capture_epoch_ms "
        "FROM assets a JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "
        "WHERE a.source_id = 'icloud' AND a.asset_id = ?", (asset_id,)).fetchone()
    width, height = width - 64, height - 48
    burst_id = f"{asset_id}-burst"
    top = frames // 3  # the picked frame is rarely the first one
    added = []
    for n, (x, y) in enumerate(BURST_CROPS[:frames - 1]):
        # CMake runs this with the stdlib alone, so no image library.
        jpeg = subprocess.run(["jpegtran", "-copy", "none", "-optimize", "-crop", f"{width}x{height}+{x}+{y}",
                               str(source)], check=True, capture_output=True).stdout
        frame_id = f"{asset_id}-{n + 1}"
        frame_thumb, frame_orig = f"{thumb_ck}-{n + 1}", f"{orig_ck}-{n + 1}"
        taken = capture_ms + (n - top + (n >= top)) * 100
        db.execute(
            "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, original_checksum, "
            "thumb_checksum, medium_checksum, resources_json, is_deleted) "
            "VALUES ('icloud', ?, ?, 'image', ?, ?, ?, ?, '', '{}', 0)",
            (f"m-{frame_id}", f"{Path(filename).stem}_{n + 1}{Path(filename).suffix}", width, height,
             frame_orig, frame_thumb))
        db.execute(
            "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, tz_offset_sec, "
            "local_day, added_epoch_ms, is_hidden, latitude, longitude, media_kinds, burst_id) "
            "SELECT source_id, ?, zone_name, ?, ?, tz_offset_sec, local_day, ?, 2, latitude, longitude, 64, ? "
            "FROM assets WHERE source_id = 'icloud' AND asset_id = ?",
            (frame_id, f"m-{frame_id}", taken, taken, burst_id, asset_id))
        db.execute("INSERT INTO asset_details (source_id, asset_id, burst_flags) VALUES ('icloud', ?, 2)", (frame_id,))
        added.append((frame_id, frame_thumb, frame_orig, jpeg, inject_synthetic_exif(jpeg, camera)))
    db.execute("UPDATE assets SET burst_id = ?, burst_top = 1, media_kinds = media_kinds | 64 "
               "WHERE source_id = 'icloud' AND asset_id = ?", (burst_id, asset_id))
    db.execute("INSERT INTO asset_details (source_id, asset_id, burst_flags) VALUES ('icloud', ?, 20)", (asset_id,))
    return added


def burst_keys(session: Path) -> str:
    """The keys that open the burst in the viewer: along the grid, newest first, to its tile."""
    with closing(sqlite3.connect(session / "data/chitra/catalog.db")) as db:
        newer, = db.execute(
            "SELECT COUNT(*) FROM assets WHERE source_id = 'icloud' AND is_hidden = 0 AND is_deleted = 0 "
            "AND capture_epoch_ms > (SELECT capture_epoch_ms FROM assets WHERE burst_top)").fetchone()
    return " ".join(["Right"] * newer + ["Return"])


def build_showcase_profile(
    root: Path,
    session: Path,
    *,
    theme: str = "dark",
    lang: str = "en",
    auth: str = "connected",
    info_open: bool = False,
    held_deletions: int = 0,
    recently_deleted: bool = False,
) -> dict:
    """Populate a private Chitra HOME/XDG profile with the curated 100-item CC0 showcase library.

    ``recently_deleted`` moves a dozen of its photos to Recently Deleted (the "deleted" preset)."""
    cc0_dir = root / "fixtures/cc0"
    manifest_path = cc0_dir / "manifest.json"
    if not manifest_path.is_file():
        raise FileNotFoundError(f"Missing CC0 fixture manifest: {manifest_path}")
    manifest = json.loads(manifest_path.read_text())
    assets = manifest["assets"]

    for sub in ("home", "data/chitra", "cache/chitra/thumbs/cc0", "cache/chitra/display/cc0",
                "cache/chitra/videos/cc0", "config", "state"):
        (session / sub).mkdir(parents=True, exist_ok=True)

    _write_theme(session, theme)
    _write_language(session, lang)

    settings_lines = ["[ui]", f"info_panel_open={'true' if info_open else 'false'}"]
    if auth == "paused":
        settings_lines += ["", "[icloud]", "sync_paused=true"]
    (session / "data/chitra/settings.ini").write_text("\n".join(settings_lines) + "\n")

    if auth != "offline":
        write_mock_sidecar(session / "mock_sidecar.py", auth_mode=auth)
        # The app connects to the library's socket: tests/standin_server.py puts the mock behind it.
        launcher = session / "mock_sidecar"
        launcher.write_text(f"#!/bin/sh\nexec python3 -I -S '{ROOT / 'tests/standin_server.py'}' "
                            f"'{session / 'mock_sidecar.py'}' \"$@\"\n")
        launcher.chmod(0o755)

    db_path = session / "data/chitra/catalog.db"
    _apply_schema(root, db_path)

    cache_root = session / "cache/chitra"
    max_capture = max(a["capture_epoch_ms"] for a in assets)

    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute(
            "INSERT OR REPLACE INTO sources (source_id, kind, label, config_json, last_opened_epoch_ms) "
            "VALUES ('icloud', 'icloud', 'iCloud Photos', '{}', ?)",
            (max_capture,),
        )
        db.execute(
            "INSERT OR REPLACE INTO sources (source_id, kind, label, config_json, last_opened_epoch_ms) "
            "VALUES ('icloud_shared', 'icloud_shared', 'Shared Albums', '{}', ?)",
            (max_capture,),
        )

        album_members: dict[str, list[tuple[str, int]]] = {name: [] for name in ALBUM_ORDER}
        primary_count = 0
        shared_lib_count = 0

        for idx, entry in enumerate(assets):
            asset_id = f"cc0-{idx + 1:03d}"
            master_id = f"m-{asset_id}"
            kind = entry["kind"]
            is_video = kind == "video"
            is_live = kind == "live"
            zone = SHARED_ZONE if entry.get("shared_library") else "PrimarySync"
            if zone == "PrimarySync":
                primary_count += 1
            else:
                shared_lib_count += 1

            filename = _asset_filename(idx, entry)
            thumb_ck = f"cc0th_{entry['sha256'][:20]}"
            orig_ck = f"cc0or_{entry['sha256'][:20]}"
            capture_ms = int(entry["capture_epoch_ms"])
            tz_sec = int(entry["tz_offset_sec"])
            local_day = int(entry["local_day"])
            duration_ms = int(entry.get("duration_ms", 0)) if is_video else 0

            src_jpg = cc0_dir / entry["file"]
            raw_jpg = src_jpg.read_bytes()
            thumb_rel = f"thumbs/cc0/{entry['file']}"
            display_rel = f"display/cc0/{entry['file']}"
            thumb_dst = cache_root / thumb_rel
            display_dst = cache_root / display_rel
            shutil.copyfile(src_jpg, thumb_dst)
            display_bytes = inject_synthetic_exif(raw_jpg, entry.get("camera", {}))
            display_dst.write_bytes(display_bytes)

            db.execute(
                "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, "
                "original_checksum, thumb_checksum, medium_checksum, resources_json, is_deleted) "
                "VALUES ('icloud', ?, ?, ?, ?, ?, ?, ?, '', '{}', 0)",
                (master_id, filename, "video" if is_video else "image",
                 int(entry["width"]), int(entry["height"]), orig_ck, thumb_ck),
            )
            db.execute(
                "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, "
                "tz_offset_sec, local_day, added_epoch_ms, is_favorite, is_hidden, is_deleted, "
                "is_live_photo, has_adjustments, edited_checksum, latitude, longitude, duration_ms, "
                "media_kinds) "
                "VALUES ('icloud', ?, ?, ?, ?, ?, ?, ?, ?, 0, 0, ?, 0, '', ?, ?, ?, ?)",
                (asset_id, zone, master_id, capture_ms, tz_sec, local_day, capture_ms,
                 int(bool(entry.get("favorite"))), int(is_live),
                 entry.get("latitude"), entry.get("longitude"), duration_ms, _media_kinds(entry)),
            )
            db.execute(
                "INSERT OR REPLACE INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
                "VALUES (?, 'thumb', ?, ?, ?)",
                (thumb_ck, thumb_rel, thumb_dst.stat().st_size, max_capture),
            )
            db.execute(
                "INSERT OR REPLACE INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
                "VALUES (?, 'display', ?, ?, ?)",
                (f"icloud|{asset_id}", display_rel, len(display_bytes), max_capture),
            )

            video_file = entry.get("video_file")
            if video_file and (is_video or is_live):
                src_mp4 = cc0_dir / video_file
                video_rel = f"videos/cc0/{video_file}"
                video_dst = cache_root / video_rel
                shutil.copyfile(src_mp4, video_dst)
                db.execute(
                    "INSERT OR REPLACE INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
                    "VALUES (?, 'video', ?, ?, ?)",
                    (f"icloud|{asset_id}", video_rel, video_dst.stat().st_size, max_capture),
                )

            album_name = entry.get("album")
            if album_name in album_members:
                album_members[album_name].append((asset_id, capture_ms))

            if entry.get("id") == BURST_PHOTO:
                for frame_id, frame_ck, _, thumb, display in add_burst(
                        db, asset_id, src_jpg, entry.get("camera", {}), BURST_FRAMES):
                    for key, tier, data in ((frame_ck, "thumb", thumb), (f"icloud|{frame_id}", "display", display)):
                        rel = f"{tier}{'s' if tier == 'thumb' else ''}/cc0/{frame_id}.jpg"
                        (cache_root / rel).write_bytes(data)
                        db.execute(
                            "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
                            "VALUES (?, ?, ?, ?, ?)", (key, tier, rel, len(data), max_capture))

        if recently_deleted:
            noon = datetime.combine(datetime.now().date(), datetime.min.time()).timestamp() * 1000 + 12 * 3600_000
            picked = [row[0] for row in db.execute(
                "SELECT asset_id FROM assets WHERE source_id = 'icloud' AND rowid % 4 = 3 ORDER BY rowid LIMIT ?",
                (len(RECENTLY_DELETED_DAYS),))]
            for asset_id, days in zip(picked, RECENTLY_DELETED_DAYS):
                db.execute(
                    "UPDATE assets SET is_deleted = 1, in_recently_deleted = 1, expunge_epoch_ms = ? "
                    "WHERE source_id = 'icloud' AND asset_id = ?",
                    (int(noon + days * 86_400_000) if days else 0, asset_id),
                )

        # Trips folder + realistic user albums
        db.execute(
            "INSERT INTO albums (source_id, album_id, zone_name, kind, title, parent_id, position, "
            "sort_ascending, cover_asset_id, item_count, updated_epoch_ms, is_deleted) "
            "VALUES ('icloud', 'trips', 'PrimarySync', 'folder', 'Trips', '', 0, 1, '', 0, ?, 0)",
            (max_capture,),
        )
        for pos, title in enumerate(ALBUM_ORDER, start=1):
            members = album_members[title]
            if not members:
                continue
            album_id = "album-" + hashlib.sha1(title.encode()).hexdigest()[:10]
            parent_id = ALBUM_FOLDERS.get(title, "")
            cover_id = members[0][0]
            updated = max(ts for _, ts in members)
            db.execute(
                "INSERT INTO albums (source_id, album_id, zone_name, kind, title, parent_id, position, "
                "sort_ascending, cover_asset_id, item_count, updated_epoch_ms, is_deleted) "
                "VALUES ('icloud', ?, 'PrimarySync', 'album', ?, ?, ?, 1, ?, ?, ?, 0)",
                (album_id, title, parent_id, pos, cover_id, len(members), updated),
            )
            for member_pos, (aid, ts) in enumerate(members):
                db.execute(
                    "INSERT OR IGNORE INTO album_assets (source_id, album_id, asset_id, position, added_epoch_ms) "
                    "VALUES ('icloud', ?, ?, ?, ?)",
                    (album_id, aid, member_pos, ts),
                )

        # Two curated Shared Albums (their own source so they stay out of the main library grid)
        shared_specs = [
            ("shared-weekend", "Weekend Table", [e for e in assets if e["album"] == "Everyday Moments"][:6]),
            ("shared-roadtrip", "Road Trip", [e for e in assets if e["album"] == "California Coast"][:8]),
        ]
        for s_idx, (salbum_id, stitle, sentries) in enumerate(shared_specs):
            zone = f"SharedStream:{salbum_id}"
            cover_id = ""
            for m_pos, entry in enumerate(sentries):
                aid = f"{salbum_id}-{m_pos + 1:02d}"
                mid = f"m-{aid}"
                if not cover_id:
                    cover_id = aid
                thumb_ck = f"cc0th_{entry['sha256'][:20]}"
                orig_ck = f"cc0or_{entry['sha256'][:20]}"
                ts = int(entry["capture_epoch_ms"])
                db.execute(
                    "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, "
                    "original_checksum, thumb_checksum, medium_checksum, resources_json, is_deleted) "
                    "VALUES ('icloud_shared', ?, ?, 'image', ?, ?, ?, ?, '', '{}', 0)",
                    (mid, f"SHARED_{m_pos + 1:03d}.JPG", int(entry["width"]), int(entry["height"]), orig_ck, thumb_ck),
                )
                db.execute(
                    "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, "
                    "tz_offset_sec, local_day, added_epoch_ms, is_favorite, is_hidden, is_deleted, "
                    "is_live_photo, has_adjustments, edited_checksum, latitude, longitude, duration_ms) "
                    "VALUES ('icloud_shared', ?, ?, ?, ?, ?, ?, ?, 0, 0, 0, 0, 0, '', ?, ?, 0)",
                    (aid, zone, mid, ts, int(entry["tz_offset_sec"]), int(entry["local_day"]), ts,
                     entry.get("latitude"), entry.get("longitude")),
                )
                db.execute(
                    "INSERT OR REPLACE INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
                    "VALUES (?, 'display', ?, ?, ?)",
                    (f"icloud_shared|{aid}", f"display/cc0/{entry['file']}",
                     (cache_root / f"display/cc0/{entry['file']}").stat().st_size, max_capture),
                )
                db.execute(
                    "INSERT OR IGNORE INTO album_assets (source_id, album_id, asset_id, position, added_epoch_ms, "
                    "can_remove) VALUES ('icloud_shared', ?, ?, ?, ?, ?)",
                    (salbum_id, aid, m_pos, ts, m_pos % 3 != 1),  # every third is someone else's
                )
            db.execute(
                "INSERT INTO albums (source_id, album_id, zone_name, kind, title, parent_id, position, "
                "sort_ascending, cover_asset_id, item_count, updated_epoch_ms, is_deleted, can_post) "
                "VALUES ('icloud_shared', ?, ?, 'shared', ?, '', ?, 1, ?, ?, ?, 0, 1)",
                (salbum_id, zone, stitle, s_idx, cover_id, len(sentries), max_capture),
            )

        db.execute(
            "INSERT INTO sync_zones (source_id, zone_name, sync_token, total_remote_count, "
            "initial_crawl_done, last_sync_epoch_ms) VALUES ('icloud', 'PrimarySync', 'showcase-token', ?, 1, ?)",
            (primary_count, max_capture),
        )
        db.execute(
            "INSERT INTO sync_zones (source_id, zone_name, sync_token, total_remote_count, "
            "initial_crawl_done, last_sync_epoch_ms) VALUES ('icloud', ?, 'showcase-shared-token', ?, 1, ?)",
            (SHARED_ZONE, shared_lib_count, max_capture),
        )
        # Every few photos, so that the review looks like a library and not like its newest days.
        db.execute(
            "INSERT INTO pending_deletions (source_id, asset_id, held) SELECT 'icloud', asset_id, 1 FROM assets "
            "WHERE source_id = 'icloud' AND is_hidden = 0 ORDER BY substr(asset_id, -1), asset_id LIMIT ?",
            (held_deletions,),
        )

    return {
        "assets": len(assets),
        "photos": manifest["counts"]["photos"],
        "live_photos": manifest["counts"]["live_photos"],
        "videos": manifest["counts"]["videos"],
        "albums": len([a for a in ALBUM_ORDER if album_members[a]]),
        "shared_albums": len(shared_specs),
        "theme": theme,
        "lang": lang,
        "auth": auth,
    }


def showcase_environment(session: Path, inherited: dict[str, str], *, auth: str = "connected",
                         offscreen: bool = True) -> dict[str, str]:
    """Build an isolated environment pointing Chitra at a disposable showcase session."""
    drop_prefixes = ("CHITRA_", "OMARCHY_LOOK_", "QT_", "QML_", "QSG_") if offscreen else ("CHITRA_", "OMARCHY_LOOK_")
    env = {k: v for k, v in inherited.items() if not k.startswith(drop_prefixes)}
    for key, sub in (("HOME", "home"), ("XDG_DATA_HOME", "data"), ("XDG_CACHE_HOME", "cache"),
                     ("XDG_CONFIG_HOME", "config"), ("XDG_STATE_HOME", "state")):
        env[key] = str(session / sub)
    if offscreen:
        env.update(QT_QPA_PLATFORM="offscreen", QT_QUICK_BACKEND="software", QT_SCALE_FACTOR="1")
    # The app would otherwise set up the image index by itself: a download of over a GB.
    env["CHITRA_SEARCH_INDEX"] = "manual"
    # A preset that turns it on for a shot must leave nothing running in a session that is deleted.
    env["CHITRA_WORK_AFTER_CLOSE"] = "0"
    if auth == "offline":
        env.update(CHITRA_OFFLINE="1", CHITRA_SYNC_BIN="/usr/bin/false",
                   CHITRA_ICLOUD_WRITES="0")
    else:
        env.update(CHITRA_OFFLINE="0", CHITRA_SYNC_BIN=str(session / "mock_sidecar"),
                   CHITRA_ICLOUD_WRITES="1")
    return env


def make_index(root: Path, session: Path) -> sqlite3.Connection:
    """An empty image index, as the worker makes it, of the stand-in models STAND_INS names."""
    spec = importlib.util.spec_from_file_location("chitra_index", root / "share/index/chitra_index.py")
    worker = sys.modules["chitra_index"] = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(worker)
    db = worker.Index(session / "data/chitra/index.db", SimpleNamespace(name="fake", revision="1", dim=4)).open_for_build()
    with db:
        db.execute("INSERT INTO meta VALUES ('ocr', '1'), ('faces', '1')")
    return db


STAND_INS = {"CHITRA_INDEX_MODEL": "fake 1 4", "CHITRA_INDEX_FACE_MODEL": "fake-faces 8 0.46"}


def add_faces(db: sqlite3.Connection, catalog: sqlite3.Connection, photos: list[list[str]], looked_at: int) -> None:
    """Put a face of the n-th person into each of ``photos[n]``, and say that faces were looked for in the
    first ``looked_at`` photos as they are."""
    key_hash = sys.modules["chitra_index"].key_hash
    library = catalog.execute("SELECT a.asset_id, COALESCE(NULLIF(m.thumb_checksum, ''), a.source_id || '|' || a.asset_id) "
                              "FROM assets a LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "
                              "WHERE a.source_id = 'icloud' AND a.media_kinds & 1 = 0 AND NOT a.is_deleted AND NOT a.is_hidden ORDER BY a.asset_id").fetchall()
    for n, (asset, key) in enumerate(library):
        db.execute("INSERT INTO face_photos (id, source_id, asset_id, state, image_key, model) VALUES (?, 'icloud', ?, 'read', ?, 'fake-faces')",
                   (n, asset, key_hash(key) if n < looked_at else 0))
    for n, assets in enumerate(photos):
        db.executemany("INSERT INTO faces SELECT id, ?, 0, 0, 50, 50, 0.9, ? FROM face_photos WHERE asset_id = ?",
                       [(n, stand_in_face(n), asset) for asset in assets])
    # How the real models score these photos as covers: what `chitra index` wrote for this library.
    covers = json.loads((Path(__file__).resolve().parents[1] / "fixtures/cc0/covers.json").read_text())
    db.executemany("UPDATE face_photos SET look = ?, place = ?, focus_x = ?, focus_y = ? WHERE asset_id = ?",
                   [(*scores, asset) for asset, scores in covers.items()])


def stage_covers(root: Path, session: Path) -> dict[str, str]:
    """An image index that says no more than how the photos look as covers."""
    with closing(sqlite3.connect(session / "data/chitra/catalog.db")) as catalog, closing(make_index(root, session)) as db, db:
        add_faces(db, catalog, [], 96)
    return dict(STAND_INS)


def stand_in_face(person: int) -> bytes:
    return struct.pack("<8e", *(float(n == person) for n in range(8)))


def stage_search(root: Path, session: Path, found: tuple[int, ...] | None) -> dict[str, str]:
    """Give the showcase library someone named Anna and, unless ``found`` is None, an image index in which
    those photos are the best for any description, and all of her. Returns the environment it needs."""
    with closing(sqlite3.connect(session / "data/chitra/catalog.db")) as catalog:
        with catalog:
            catalog.execute("INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p-anna', 'Anna')")
        if found is None:
            return {}
        with catalog:  # her picture has left the cache since
            catalog.execute("INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES ('icloud', 'anna', 'p-anna', 1)")
        ids = [f"cc0-{number:03d}" for number in found]
        with closing(make_index(root, session)) as db, db:
            # A description's vector is always (1, 0, 0, 0) in tests/search_worker.py; the app ranks the photos itself.
            db.executemany("INSERT INTO embeddings (source_id, asset_id, image_key, vector) VALUES ('icloud', ?, 0, ?)",
                           [(asset, struct.pack("<4e", 1 - rank / 100, 0, 0, 0)) for rank, asset in enumerate(ids)])
            db.execute("INSERT INTO face_crops VALUES ('anna', '', 'fake-faces', ?)", (stand_in_face(0),))
            add_faces(db, catalog, [ids], 96)
    worker = session / "index-worker"
    worker.mkdir()
    (worker / "answer.json").write_text(json.dumps({"ids": ids}))
    return {"CHITRA_INDEX_WORKER": f'"{sys.executable}" "{root / "tests/search_worker.py"}" "{worker}"', **STAND_INS}


def stage_texts(session: Path, texts: dict[int, str]) -> None:
    """Say in the image index that stage_search made that these texts were read in these photos."""
    with closing(sqlite3.connect(session / "data/chitra/index.db")) as db, db:
        db.executemany("INSERT INTO ocr (id, source_id, asset_id, state, image_key, rule) VALUES (?, 'icloud', ?, 'read', 0, '')",
                       [(number, f"cc0-{number:03d}") for number in texts])
        db.executemany("INSERT INTO ocr_text (rowid, text) VALUES (?, ?)", texts.items())


def stage_index(root: Path, session: Path, status: dict) -> dict[str, str]:
    """An index worker that answers ``status``, and is a third of the way when told to build."""
    worker = session / "index-worker"
    worker.mkdir(exist_ok=True)
    (worker / "status.json").write_text(json.dumps(status))
    (worker / "build.json").write_text(json.dumps({"lines": [
        {"event": "progress", "stage": "images", "done": 4200, "total": 12800, "rate": 16.0, "provider": "cuda"}]}))
    (worker / "hold-build").touch()
    return {"CHITRA_INDEX_WORKER": f'"{sys.executable}" "{root / "tests/search_worker.py"}" "{worker}"'}


def stage_reader(root: Path, session: Path, state: str) -> dict[str, str]:
    """A computer that can check photos, whatever this one can, with the setting "off", or on with the model "downloading", "ready" or "failed"."""
    worker = session / "index-worker"
    worker.mkdir(exist_ok=True)
    (worker / "reader-status.json").write_text(json.dumps(
        {"usable": True, "ready": state == "ready", "missing_bytes": 0 if state == "ready" else 4266562966, "runtime_downloaded": True}))
    if state == "ready":
        model = session / "data/chitra/models/qwen3-vl-reranker-2b/revision"
        model.mkdir(parents=True, exist_ok=True)
        (model / "ready.json").write_text("{}")
    (worker / "reader-get.json").write_text(json.dumps({"lines": [
        {"event": "download", "done_bytes": 1240000000, "total_bytes": 4266562966}, *(
            [{"error": {"code": "download_failed", "message": "no network"}}] if state == "failed" else [])],
        "exit": 13 if state == "failed" else 0}))
    if state == "downloading":
        (worker / "hold-reader").touch()
    if state != "off":
        config = session / "config/chitra/config.toml"
        config.parent.mkdir(parents=True, exist_ok=True)
        with config.open("a") as settings:
            settings.write("\n[search]\ncheck = true\n")
    return {"CHITRA_INDEX_WORKER": f'"{sys.executable}" "{root / "tests/search_worker.py"}" "{worker}"'}


def stage_people(root: Path, session: Path, found: tuple[int, ...] | None = None) -> dict[str, str]:
    """Name eight people, whose faces are painted portraits (fixtures/portraits: the CC0 pack has no
    faces fit for it), with an image index of the photos they are in. ``found``: those of the first one."""
    data, faces = session / "data/chitra", session / "cache/chitra/faces"
    people = [("Eleanor", "leyster", 41), ("Vincent", "vangogh", 34), ("George", "crop-washington", 22),
              ("Ginevra", "ginevra", 17), ("Thomas", "crop-jefferson", 12), ("John", "crop-adams", 9),
              ("Edgar", "degas", 6), ("Mia", None, None)]
    with closing(sqlite3.connect(data / "catalog.db")) as catalog, catalog, closing(make_index(root, session)) as db, db:
        for n, (name, picture, _) in enumerate(people):
            catalog.execute("INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', ?, ?)", (name, name))
            if picture is None:
                continue
            catalog.execute("INSERT INTO face_crops (source_id, crop_id, person_id, checksum, cached) VALUES ('icloud', ?, ?, 'v', 1)",
                            (picture, name))
            digest = hashlib.sha256(f"icloud|{picture}".encode()).hexdigest()
            file = faces / digest[:2] / digest[2:4] / f"{digest}.jpg"
            file.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(root / f"fixtures/portraits/{picture}.jpg", file)
            stat = file.stat()
            db.execute("INSERT INTO face_crops VALUES (?, ?, 'fake-faces', ?)",
                       (picture, f"{picture}|{stat.st_size}|{stat.st_mtime_ns}", stand_in_face(n)))
        pictures = [asset for asset, in catalog.execute("SELECT asset_id FROM assets WHERE source_id = 'icloud' AND media_kinds & 1 = 0 "
                                                              "AND NOT is_deleted AND NOT is_hidden ORDER BY asset_id")]
        photos = [pictures[:count or 0] for _, _, count in people]
        if found:
            photos[0] = [f"cc0-{number:03d}" for number in found]
        add_faces(db, catalog, photos, 92)
    return dict(STAND_INS)


def stage_details(session: Path) -> None:
    """After stage_people: give the newest photo what the Info panel can show. Two people the index named, text it read,
    the way the camera looked, and photos of the same town from that day and other years."""
    data = session / "data/chitra"
    with closing(sqlite3.connect(data / "catalog.db")) as catalog, catalog:
        newest, latitude, longitude, day = catalog.execute(
            "SELECT asset_id, latitude, longitude, local_day FROM assets WHERE source_id = 'icloud' ORDER BY capture_epoch_ms DESC LIMIT 1").fetchone()
        catalog.execute("INSERT INTO asset_details (source_id, asset_id, direction) VALUES ('icloud', ?, 215)", (newest,))
        catalog.execute("INSERT INTO library_members (member, user_id, given_name) VALUES (1, '_eleanor', 'Eleanor')")
        catalog.execute("INSERT INTO asset_contributors SELECT rowid, 1 FROM assets WHERE source_id = 'icloud' AND asset_id = ?", (newest,))
        older = [asset for asset, in catalog.execute(
            "SELECT MIN(asset_id) FROM assets WHERE source_id = 'icloud' AND local_day / 10000 < ? GROUP BY local_day / 10000", (day // 10000,))]
        same_day = [asset for asset, in catalog.execute(
            "SELECT asset_id FROM assets WHERE source_id = 'icloud' AND local_day = ? AND asset_id != ? LIMIT 2", (day, newest))]
        catalog.executemany("UPDATE assets SET latitude = ?, longitude = ? WHERE source_id = 'icloud' AND asset_id = ?",
                            [(latitude, longitude, asset) for asset in older + same_day])
        # As the app names them, a few seconds after it starts.
        catalog.execute("INSERT INTO asset_towns SELECT rowid, latitude, longitude, 'Lucerne' FROM assets WHERE latitude = ? AND longitude = ?",
                        (latitude, longitude))
    with closing(sqlite3.connect(data / "index.db")) as index, index:
        photo, = index.execute("SELECT id FROM face_photos WHERE asset_id = ?", (newest,)).fetchone()
        index.execute("INSERT INTO meta VALUES ('names', 'fake-faces')")
        index.execute("DELETE FROM faces WHERE photo = ? AND n > 1", (photo,))
        index.execute("INSERT INTO face_names VALUES (?, 0, 'Eleanor', 0.9), (?, 1, 'Vincent', 0.8)", (photo, photo))
        index.execute("INSERT INTO ocr (id, source_id, asset_id, state, image_key, rule) VALUES (1, 'icloud', ?, 'read', 0, '')", (newest,))
        index.execute("INSERT INTO ocr_text (rowid, text) VALUES (1, ?)", ("Panorama trail\nOpen daily 9:00–18:00\ntickets@summit.example",))


def overlay_cc0_pool(root: Path, cache_dir: Path) -> int:
    """Replace geometric bench-fixture pool JPEGs in a private preview cache with real CC0 photos.

    Leaves chitra_bench_fixture and its content_hash completely untouched; only swaps the
    pool image files on disk inside an isolated preview session, matching each aspect's
    display image with its primary thumbnail variant.
    """
    cc0_dir = root / "fixtures/cc0"
    manifest_path = cc0_dir / "manifest.json"
    if not manifest_path.is_file():
        return 0
    assets = [a for a in json.loads(manifest_path.read_text()).get("assets", []) if a.get("kind") == "photo"]
    if not assets:
        return 0
    landscapes = [a for a in assets if a["width"] > a["height"]]
    portraits = [a for a in assets if a["height"] > a["width"]]
    squares = [a for a in assets if abs(a["width"] - a["height"]) <= 0.1 * max(a["width"], a["height"])] or landscapes

    aspect_offsets = {"4x3": 0, "3x4": 0, "16x9": 3, "9x16": 3, "screen": 6, "1x1": 0, "3x2": 6, "pano": 9}

    def pick_for(name: str) -> dict:
        stem = Path(name).stem
        parts = stem.split("-", 1)
        aspect = parts[0]
        variant = int(parts[1]) if len(parts) == 2 and parts[1].isdigit() else 0
        if aspect in ("3x4", "9x16", "screen"):
            choices = portraits or assets
        elif aspect == "1x1":
            choices = squares
        else:
            choices = landscapes or assets
        base = aspect_offsets.get(aspect, 0)
        return choices[(base + variant) % len(choices)]

    replaced = 0
    for sub in ("thumbs/pool", "display/pool"):
        pool_dir = cache_dir / sub
        if not pool_dir.is_dir():
            continue
        is_display = sub.startswith("display/")
        for dst in sorted(pool_dir.glob("*.jpg")):
            pick = pick_for(dst.name)
            raw = (cc0_dir / pick["file"]).read_bytes()
            if is_display:
                raw = inject_synthetic_exif(raw, pick.get("camera", {}))
            dst.write_bytes(raw)
            replaced += 1
    return replaced


def ensure_binary(root: Path) -> Path:
    subprocess.run([str(root / "bin/build"), "chitra"], check=True)
    return root / "build/chitra"


def launch_command(root: Path, binary: Path, session: Path, *, proposal: int = 0) -> list[str]:
    """How a shot starts the app: directly, or through `chitra propose album` on a private bus."""
    if not proposal:
        return [str(binary)]
    with closing(sqlite3.connect(session / "data/chitra/catalog.db")) as db:
        ids = [row[0] for row in db.execute(
            "SELECT asset_id FROM assets WHERE source_id='icloud' AND is_hidden=0 AND is_deleted=0 "
            "ORDER BY capture_epoch_ms DESC LIMIT ?", (proposal,))]
    return ["dbus-run-session", "--config-file", str(root / "tests/session-bus.conf"), "--",
            str(binary), "propose", "album", "Golden Hour", *ids]


def capture_shot(
    root: Path,
    binary: Path,
    output_png: Path,
    *,
    view: str = "grid",
    theme: str = "dark",
    lang: str = "en",
    auth: str = "connected",
    size: str = "1280x800",
    keys: str | None = None,
    delay_ms: int | None = None,
    offscreen: bool = True,
) -> Path:
    preset = VIEW_PRESETS[view]
    if view in ("burst", "bursts") and not shutil.which("jpegtran"):
        raise RuntimeError(f"The {view} view needs jpegtran, from libjpeg-turbo's tools")
    output_png.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="chitra-shot-") as tmp:
        session = Path(tmp)
        staged_png = session / "capture.png"
        build_showcase_profile(
            root, session, theme=theme, lang=lang, auth=auth,
            info_open=bool(preset["info_open"]), held_deletions=preset.get("held_deletions", 0),
            recently_deleted=bool(preset.get("recently_deleted")),
        )
        actual_keys = preset["keys"] if keys is None else keys
        actual_delay = preset["delay_ms"] if delay_ms is None else delay_ms
        if preset.get("burst") and keys is None:
            actual_keys = burst_keys(session)
            if delay_ms is None:
                actual_delay += 300 * actual_keys.count("Right")  # the app presses a key every 300 ms
        env = showcase_environment(session, os.environ, auth=auth, offscreen=offscreen)
        env["OMARCHY_LOOK_SCREENSHOT"] = str(staged_png)
        env["OMARCHY_LOOK_SIZE"] = size
        env["OMARCHY_LOOK_DELAY_MS"] = str(actual_delay)
        if actual_keys:
            env["OMARCHY_LOOK_KEYS"] = actual_keys
        if preset.get("view"):
            env["CHITRA_LOOK_VIEW"] = preset["view"]
        if preset.get("album"):
            source_id, title = preset["album"]
            with closing(sqlite3.connect(session / "data/chitra/catalog.db")) as conn:
                album_id = conn.execute("SELECT album_id FROM albums WHERE source_id = ? AND title = ?",
                                        (source_id, title)).fetchone()[0]
            env["CHITRA_LOOK_ALBUM"] = f"{source_id}/{album_id}"
        if preset.get("open"):
            env["CHITRA_LOOK_OPEN"] = preset["open"]
        if preset.get("open_with"):
            env["CHITRA_LOOK_OPEN_WITH"] = json.dumps(preset["open_with"])
        if preset.get("type"):
            env["CHITRA_LOOK_TYPE"] = preset["type"]
        if preset.get("search"):
            env["CHITRA_LOOK_SEARCH"] = preset["search"]
        if (preset.get("search") or preset.get("found")) and not preset.get("people"):
            env.update(stage_search(root, session, preset.get("found")))
        if preset.get("texts"):
            stage_texts(session, preset["texts"])
        if "likely" in preset:
            env["CHITRA_LOOK_CHECK"] = "1"
            (session / "index-worker/check.json").write_text(json.dumps(
                {"likely": {f"icloud:cc0-{number:03d}": preset["likely"].get(number, 0.1) for number in preset["found"]}}))
        if preset.get("held"):
            env.update(stage_search(root, session, preset["held"]))
            (session / "index-worker/hold").touch()
        if preset.get("people"):
            env.update(stage_people(root, session, preset.get("found")))
        if preset.get("details"):
            stage_details(session)
        if preset.get("covers"):
            env.update(stage_covers(root, session))
        if preset.get("index"):
            env.update(stage_index(root, session, preset["index"]))
        if preset.get("reader"):
            env.update(stage_reader(root, session, preset["reader"]))
        if preset.get("auto_index"):
            env["CHITRA_SEARCH_INDEX"] = "auto"
        if preset.get("activity"):
            (session / "activity").touch()
        if preset.get("index_runs"):
            env["CHITRA_LOOK_INDEX"] = "1"
        proposal = preset.get("proposal", 0)
        proc = subprocess.run(launch_command(root, binary, session, proposal=proposal),
                              env=env, capture_output=True, text=True, timeout=45)
        # The app quits with the proposal unanswered, which the command reports as cancelled (3).
        if proc.returncode != (3 if proposal else 0):
            raise RuntimeError(f"chitra exited {proc.returncode}:\n{proc.stderr}")
        for bad in ("qrc:/Main.qml:", "qrc:/Sidebar.qml:", "TypeError:", "ReferenceError:"):
            if bad in proc.stderr:
                raise RuntimeError(f"Unexpected QML error while capturing {output_png.name}:\n{proc.stderr}")
        if not staged_png.is_file() or staged_png.stat().st_size == 0:
            raise RuntimeError(f"Screenshot was not written: {output_png}")
        fd, tmp_name = tempfile.mkstemp(
            dir=output_png.parent, prefix=f".{output_png.name}.", suffix=".tmp"
        )
        os.close(fd)
        tmp_dest = Path(tmp_name)
        try:
            shutil.copyfile(staged_png, tmp_dest)
            os.replace(tmp_dest, output_png)
        except BaseException:
            tmp_dest.unlink(missing_ok=True)
            raise
    return output_png


def capture_docs_bundle(root: Path, binary: Path, out_dir: Path, *, offscreen: bool = True) -> list[Path]:
    """Regenerate README and guide showcase screenshots and the 1280x640 GitHub Social Preview."""
    jobs = [
        ("screenshot.png",       "grid",  "dark",  "1280x800", None,       1500),
        ("screenshot-search.png", "search", "dark", "1280x800", "+ + + + + +", 2200),
        ("screenshot-shelf.png", "search-shelf", "dark", "1280x800", None, 2200),
        ("screenshot-viewer.png","info",  "dark",  "1280x800", "Return",   1800),
        ("screenshot-map.png",   "map",   "dark",  "1280x800", "P",        2200),
        ("screenshot-light.png", "grid",  "light", "1280x800", None,       1500),
        ("social-preview.png",   "grid",  "dark",  "1280x640", None,       1500),
    ]
    written = []
    for filename, view, theme, size, keys, delay_ms in jobs:
        dest = out_dir / filename
        print(f"Capturing {dest.relative_to(root) if dest.is_relative_to(root) else dest} ({view}, {theme}, {size})...",
              flush=True)
        capture_shot(root, binary, dest, view=view, theme=theme, lang="en",
                     auth="connected", size=size, keys=keys, delay_ms=delay_ms, offscreen=offscreen)
        written.append(dest)
    return written


def capture_qa_bundle(root: Path, binary: Path, out_dir: Path, *, offscreen: bool = True) -> list[Path]:
    """Capture a compact CC0 showcase set for ./bin/qa pr and ./bin/qa release artifacts."""
    scripts_dir = str(Path(__file__).resolve().parent)
    if scripts_dir not in sys.path:
        sys.path.insert(0, scripts_dir)
    import qa_smoke

    jobs = [
        ("showcase-grid-dark.png",  "grid", "dark",  "1280x800", None,     1400),
        ("showcase-grid-light.png", "grid", "light", "1280x800", None,     1400),
        ("showcase-info-dark.png",  "info", "dark",  "1280x800", "Return", 1700),
        ("showcase-map-dark.png",   "map",  "dark",  "1280x800", "P",      2000),
    ]
    written = []
    for filename, view, theme, size, keys, delay_ms in jobs:
        dest = out_dir / filename
        capture_shot(root, binary, dest, view=view, theme=theme, lang="en",
                     auth="connected", size=size, keys=keys, delay_ms=delay_ms, offscreen=offscreen)
        width, height, _, distinct_colors = qa_smoke.inspect_png_pixels(dest.read_bytes())
        if width < 640 or height < 480 or distinct_colors < 12:
            raise RuntimeError(
                f"Showcase screenshot failed content check: {filename} ({width}x{height}, colors={distinct_colors})"
            )
        print(f"Verified {filename}: {width}x{height}, distinct_colors={distinct_colors}", flush=True)
        written.append(dest)
    return written


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="bin/qa shot",
        description="Capture deterministic CC0 showcase screenshots for PRs, QA review, and docs.",
    )
    parser.add_argument(
        "--view", action="append", choices=sorted(VIEW_PRESETS),
        help="View preset(s) to capture (repeatable; default: grid)",
    )
    parser.add_argument("--docs", action="store_true",
                        help="Regenerate the full README showcase set + 1280x640 social preview")
    parser.add_argument("--qa-bundle", action="store_true",
                        help="Capture and verify showcase-*.png for ./bin/qa pr and release artifacts")
    parser.add_argument("--theme", choices=("dark", "light", "both", "host"), default="dark",
                        help="Theme palette (default: dark)")
    lang_choices = tuple(sorted(p.stem for p in (ROOT / "src/i18n").glob("*.json"))) + ("host",)
    parser.add_argument("--lang", choices=lang_choices, default="en",
                        help="UI language (default: en)")
    parser.add_argument("--auth", choices=("connected", "paused", "attention", "needs_login", "offline"),
                        default="connected", help="Simulated iCloud auth/sync state (default: connected)")
    parser.add_argument("--size", default="1280x800", help="Window size WxH (default: 1280x800)")
    parser.add_argument("--keys", default=None, help="Override OMARCHY_LOOK_KEYS sequence")
    parser.add_argument("--delay-ms", type=int, default=None, help="Override settle delay in ms")
    parser.add_argument("--desktop", action="store_true",
                        help="Capture on the live Wayland/GPU display instead of offscreen")
    parser.add_argument("--binary", type=Path, default=None,
                        help="Path to an existing chitra executable (default: build/chitra)")
    parser.add_argument("--output", type=Path, default=None,
                        help="Output directory (default: docs/ for --docs, else build/qa/shots-<timestamp>)")
    args = parser.parse_args(argv)

    binary = args.binary if args.binary else ensure_binary(ROOT)
    offscreen = not args.desktop

    if args.docs:
        out_dir = args.output or (ROOT / "docs")
        written = capture_docs_bundle(ROOT, binary, out_dir, offscreen=offscreen)
        for path in written:
            print(f"Wrote {path}")
        return 0

    if args.qa_bundle:
        out_dir = args.output or (ROOT / "build/qa/showcase")
        out_dir.mkdir(parents=True, exist_ok=True)
        capture_qa_bundle(ROOT, binary, out_dir, offscreen=offscreen)
        return 0

    views = args.view or ["grid"]
    themes = ["dark", "light"] if args.theme == "both" else [args.theme]
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    out_dir = args.output or (ROOT / "build/qa" / f"shots-{stamp}")
    out_dir.mkdir(parents=True, exist_ok=True)

    for theme in themes:
        for view in views:
            suffix = f"-{args.lang}" if args.lang != "en" else ""
            auth_suffix = f"-{args.auth}" if args.auth != "connected" else ""
            dest = out_dir / f"{view}-{theme}{suffix}{auth_suffix}.png"
            print(f"Capturing {dest} ...", flush=True)
            capture_shot(
                ROOT, binary, dest, view=view, theme=theme, lang=args.lang,
                auth=args.auth, size=args.size, keys=args.keys,
                delay_ms=args.delay_ms, offscreen=offscreen,
            )
    print(f"Screenshots saved in {out_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
