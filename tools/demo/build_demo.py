#!/usr/bin/env python3
"""Build the sample library that `chitra --demo` opens (#178).

Run by CMake at build time (stdlib only): picks a trimmed set from the curated CC0 pack in
fixtures/cc0/, adds synthetic EXIF so the info panel has something to show, and writes

    OUT/catalog.db         a catalog at the current schema, as if synced from iCloud
    OUT/media/<file>       the photos (with EXIF), Live Photo clips and video it points at
    OUT/manifest.json      where each photo came from (all CC0 1.0)

The catalog's cache entries are relative to the cache folder's `demo/` subfolder; at
runtime src/demo.cpp copies OUT into a temporary data and cache folder.

Usage: build_demo.py OUT_DIR
"""
from __future__ import annotations

from contextlib import closing
import hashlib
import json
from pathlib import Path
import shutil
import sqlite3
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "sync/src"))

import qa_showcase  # noqa: E402  (EXIF, file names and album layout shared with the QA showcase)
from chitra_sync import schema  # noqa: E402

PHOTOS_PER_ALBUM = 6
# One of the smaller photos near the top of the grid is a burst (#29): the added size stays under 1 MB.
BURST_PHOTO = "010-morning-latte"
BURST_FRAMES = 6
# The owner asked for two Live Photos and one video (#178); these are the smallest clips that
# still play long enough to notice.
MOTION_IDS = ("003-kyoto-blossoms-live", "013-alpine-ridge-live", "005-paris-sunset-video")


def select(assets: list[dict]) -> list[dict]:
    """Six photos per album (the featured ones, then the smallest) plus MOTION_IDS, in pack order.

    Smallest-first keeps the package growth near the 4-5 MB the owner accepted."""
    chosen = {a["id"] for a in assets if a["id"] in MOTION_IDS}
    for album in qa_showcase.ALBUM_ORDER:
        photos = [a for a in assets if a["album"] == album and a["kind"] == "photo"]
        photos.sort(key=lambda a: (not a.get("featured"), a["bytes"]))
        chosen.update(a["id"] for a in photos[:PHOTOS_PER_ALBUM])
    return [a for a in assets if a["id"] in chosen]


def build(out: Path) -> dict:
    pack = ROOT / "fixtures/cc0"
    manifest = json.loads((pack / "manifest.json").read_text())
    assets = select(manifest["assets"])

    if out.exists():
        shutil.rmtree(out)
    media = out / "media"
    media.mkdir(parents=True)
    db_path = out / "catalog.db"
    schema.migrate(db_path, migrations=schema.load_migrations(ROOT / "share/migrations"))

    newest = max(a["capture_epoch_ms"] for a in assets)
    albums: dict[str, list[tuple[str, int]]] = {name: [] for name in qa_showcase.ALBUM_ORDER}
    zone_counts: dict[str, int] = {}
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("INSERT OR REPLACE INTO sources (source_id, kind, label, config_json, last_opened_epoch_ms) "
                   "VALUES ('icloud', 'icloud', 'iCloud Photos', '{}', ?)", (newest,))
        for idx, entry in enumerate(assets):
            asset_id = f"demo-{idx + 1:03d}"
            kind = entry["kind"]
            zone = qa_showcase.SHARED_ZONE if entry.get("shared_library") else "PrimarySync"
            zone_counts[zone] = zone_counts.get(zone, 0) + 1
            still = qa_showcase.inject_synthetic_exif((pack / entry["file"]).read_bytes(), entry.get("camera", {}))
            (media / entry["file"]).write_bytes(still)
            rel = f"demo/{entry['file']}"
            thumb_ck = f"demoth_{entry['sha256'][:20]}"
            original_ck = f"demoor_{entry['sha256'][:20]}"
            # The file Export and drag hand out is the bundled one, so its name says what it is.
            filename = str(Path(qa_showcase._asset_filename(idx, entry)).with_suffix(".MP4" if kind == "video" else ".JPG"))
            capture = int(entry["capture_epoch_ms"])
            db.execute(
                "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, "
                "original_checksum, thumb_checksum, medium_checksum, resources_json, is_deleted) "
                "VALUES ('icloud', ?, ?, ?, ?, ?, ?, ?, '', '{}', 0)",
                (f"m-{asset_id}", filename, "video" if kind == "video" else "image",
                 int(entry["width"]), int(entry["height"]), original_ck, thumb_ck))
            db.execute(
                "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, "
                "tz_offset_sec, local_day, added_epoch_ms, is_favorite, is_hidden, is_deleted, "
                "is_live_photo, has_adjustments, edited_checksum, latitude, longitude, duration_ms, media_kinds) "
                "VALUES ('icloud', ?, ?, ?, ?, ?, ?, ?, ?, 0, 0, ?, 0, '', ?, ?, ?, ?)",
                (asset_id, zone, f"m-{asset_id}", capture, int(entry["tz_offset_sec"]), int(entry["local_day"]),
                 capture, int(bool(entry.get("favorite"))), int(kind == "live"), entry.get("latitude"),
                 entry.get("longitude"), int(entry.get("duration_ms", 0)) if kind == "video" else 0,
                 qa_showcase._media_kinds(entry)))
            # The still serves as the grid thumbnail, the full-screen image and (for photos and
            # Live Photos) the original; a video's original is its clip.
            entries = [(thumb_ck, "thumb", rel, len(still)), (f"icloud|{asset_id}", "display", rel, len(still))]
            if kind in ("video", "live"):
                clip = entry["video_file"]
                shutil.copyfile(pack / clip, media / clip)
                clip_size = (media / clip).stat().st_size
                entries.append((f"icloud|{asset_id}", "video", f"demo/{clip}", clip_size))
            entries.append((original_ck, "original", f"demo/{clip}", clip_size) if kind == "video"
                           else (original_ck, "original", rel, len(still)))
            db.executemany("INSERT OR REPLACE INTO cache_entries (cache_key, tier, rel_path, size_bytes, "
                           "last_access_epoch_ms) VALUES (?, ?, ?, ?, ?)",
                           [(key, tier, path, size, newest) for key, tier, path, size in entries])
            # Without jpegtran the library has no burst: a sample isn't worth failing the app's build for.
            if entry["id"] == BURST_PHOTO and shutil.which("jpegtran"):
                for frame_id, frame_thumb, frame_original, _, image in qa_showcase.add_burst(
                        db, asset_id, pack / entry["file"], entry.get("camera", {}), BURST_FRAMES):
                    name = f"{frame_id}.jpg"
                    (media / name).write_bytes(image)
                    db.executemany(
                        "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
                        "VALUES (?, ?, ?, ?, ?)",
                        [(key, tier, f"demo/{name}", len(image), newest)
                         for key, tier in ((frame_thumb, "thumb"), (f"icloud|{frame_id}", "display"),
                                           (frame_original, "original"))])
            if entry.get("album") in albums:
                albums[entry["album"]].append((asset_id, capture))

        db.execute("INSERT INTO albums (source_id, album_id, zone_name, kind, title, parent_id, position, "
                   "sort_ascending, cover_asset_id, item_count, updated_epoch_ms, is_deleted) "
                   "VALUES ('icloud', 'trips', 'PrimarySync', 'folder', 'Trips', '', 0, 1, '', 0, ?, 0)", (newest,))
        for pos, title in enumerate(qa_showcase.ALBUM_ORDER, start=1):
            members = albums[title]
            album_id = "album-" + hashlib.sha1(title.encode()).hexdigest()[:10]
            db.execute("INSERT INTO albums (source_id, album_id, zone_name, kind, title, parent_id, position, "
                       "sort_ascending, cover_asset_id, item_count, updated_epoch_ms, is_deleted) "
                       "VALUES ('icloud', ?, 'PrimarySync', 'album', ?, ?, ?, 1, ?, ?, ?, 0)",
                       (album_id, title, qa_showcase.ALBUM_FOLDERS.get(title, ""), pos, members[0][0],
                        len(members), max(ts for _, ts in members)))
            db.executemany("INSERT INTO album_assets (source_id, album_id, asset_id, position, added_epoch_ms) "
                           "VALUES ('icloud', ?, ?, ?, ?)",
                           [(album_id, aid, i, ts) for i, (aid, ts) in enumerate(members)])
        for zone, count in zone_counts.items():
            db.execute("INSERT INTO sync_zones (source_id, zone_name, sync_token, total_remote_count, "
                       "initial_crawl_done, last_sync_epoch_ms) VALUES ('icloud', ?, 'demo', ?, 1, ?)",
                       (zone, count, newest))
    # One self-contained file: no -wal or -shm beside it to copy.
    with closing(sqlite3.connect(db_path)) as db:
        db.execute("PRAGMA journal_mode=DELETE")
        db.execute("VACUUM")

    keep = ("id", "file", "video_file", "license", "license_url", "source_title", "source_url", "artist")
    provenance = {"license": manifest["license"], "description": "Chitra's sample library (chitra --demo)",
                  "assets": [{k: a[k] for k in keep if k in a} for a in assets]}
    (out / "manifest.json").write_text(json.dumps(provenance, indent=1, ensure_ascii=False) + "\n")
    return {"assets": len(assets), "bytes": sum(p.stat().st_size for p in out.rglob("*") if p.is_file())}


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(__doc__.strip().splitlines()[-1], file=sys.stderr)
        return 2
    info = build(Path(argv[1]))
    print(f"demo library: {info['assets']} items, {info['bytes'] / 1e6:.1f} MB")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
