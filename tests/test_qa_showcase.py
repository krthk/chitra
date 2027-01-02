"""Tests for the curated CC0 showcase pack and ./bin/qa shot helper."""
import hashlib
import importlib.util
from contextlib import closing
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import sqlite3
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]


def load_showcase():
    spec = importlib.util.spec_from_file_location("qa_showcase", ROOT / "scripts/qa_showcase.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def make_hermetic_root(base: Path) -> Path:
    """Create a minimal standalone root with share/sync symlinks and a 4-asset CC0 fixture."""
    base.mkdir(parents=True, exist_ok=True)
    (base / "share").symlink_to(ROOT / "share")
    (base / "sync").symlink_to(ROOT / "sync")
    cc0 = base / "fixtures/cc0"
    cc0.mkdir(parents=True)

    # Distinct minimal valid stripped JPEGs so thumb/display identity can be checked by bytes.
    jpg_land_a = b"\xff\xd8\xff\xe0\x00\x06LANDA\x00\xff\xd9"
    jpg_land_b = b"\xff\xd8\xff\xe0\x00\x06LANDB\x00\xff\xd9"
    jpg_port_a = b"\xff\xd8\xff\xe0\x00\x06PORTA\x00\xff\xd9"
    jpg_sq_a = b"\xff\xd8\xff\xe0\x00\x06SQUAA\x00\xff\xd9"
    mp4_bytes = b"\x00\x00\x00\x18ftypmp42\x00\x00\x00\x00mp42isom"

    files = {
        "001-land-a.jpg": jpg_land_a,
        "002-land-b.jpg": jpg_land_b,
        "003-port-a.jpg": jpg_port_a,
        "003-port-a.mp4": mp4_bytes,
        "004-sq-a.jpg": jpg_sq_a,
        "004-sq-a.mp4": mp4_bytes,
    }
    for name, data in files.items():
        (cc0 / name).write_bytes(data)

    cam = {"make": "FUJIFILM", "model": "X100VI", "lens": "Fujinon 23mm f/2",
           "focal": 23.0, "focal35": 35, "f": 2.8, "shutter": [1, 500], "iso": 160}
    assets = [
        {
            "id": "001-land-a", "kind": "photo", "file": "001-land-a.jpg",
            "sha256": hashlib.sha256(jpg_land_a).hexdigest(), "bytes": len(jpg_land_a),
            "width": 1200, "height": 800, "featured": True, "album": "Swiss Alps",
            "favorite": True, "shared_library": False,
            "capture_iso": "2026-05-24T12:00:00+02:00", "capture_epoch_ms": 1779616800000,
            "tz_offset_sec": 7200, "local_day": 20260524,
            "latitude": 47.0502, "longitude": 8.3093, "place": "Lucerne, Switzerland",
            "camera": cam, "license": "CC0-1.0",
            "license_url": "https://creativecommons.org/publicdomain/zero/1.0/",
            "source_title": "File:LandA.jpg", "source_url": "https://commons.wikimedia.org/wiki/File:LandA.jpg",
        },
        {
            "id": "002-land-b", "kind": "photo", "file": "002-land-b.jpg",
            "sha256": hashlib.sha256(jpg_land_b).hexdigest(), "bytes": len(jpg_land_b),
            "width": 1200, "height": 800, "featured": False, "album": "Everyday Moments",
            "favorite": False, "shared_library": True,
            "capture_iso": "2026-05-23T12:00:00+02:00", "capture_epoch_ms": 1779530400000,
            "tz_offset_sec": 7200, "local_day": 20260523,
            "latitude": 37.7749, "longitude": -122.4194, "place": "San Francisco, USA",
            "camera": cam, "license": "CC0-1.0",
            "license_url": "https://creativecommons.org/publicdomain/zero/1.0/",
            "source_title": "File:LandB.jpg", "source_url": "https://commons.wikimedia.org/wiki/File:LandB.jpg",
        },
        {
            "id": "003-port-a", "kind": "live", "file": "003-port-a.jpg", "video_file": "003-port-a.mp4",
            "sha256": hashlib.sha256(jpg_port_a).hexdigest(),
            "video_sha256": hashlib.sha256(mp4_bytes).hexdigest(),
            "bytes": len(jpg_port_a), "video_bytes": len(mp4_bytes),
            "width": 800, "height": 1200, "duration_ms": 2400, "featured": False,
            "album": "Kyoto & Tokyo", "favorite": True, "shared_library": False,
            "capture_iso": "2026-05-22T12:00:00+09:00", "capture_epoch_ms": 1779418800000,
            "tz_offset_sec": 32400, "local_day": 20260522,
            "latitude": 35.0116, "longitude": 135.7681, "place": "Kyoto, Japan",
            "camera": cam, "license": "CC0-1.0",
            "license_url": "https://creativecommons.org/publicdomain/zero/1.0/",
            "source_title": "File:PortA.webm", "source_url": "https://commons.wikimedia.org/wiki/File:PortA.webm",
        },
        {
            "id": "004-sq-a", "kind": "video", "file": "004-sq-a.jpg", "video_file": "004-sq-a.mp4",
            "sha256": hashlib.sha256(jpg_sq_a).hexdigest(),
            "video_sha256": hashlib.sha256(mp4_bytes).hexdigest(),
            "bytes": len(jpg_sq_a), "video_bytes": len(mp4_bytes),
            "width": 800, "height": 800, "duration_ms": 5000, "featured": False,
            "album": "California Coast", "favorite": False, "shared_library": False,
            "capture_iso": "2026-05-21T12:00:00-07:00", "capture_epoch_ms": 1779390000000,
            "tz_offset_sec": -25200, "local_day": 20260521,
            "latitude": 36.2704, "longitude": -121.8081, "place": "Big Sur, USA",
            "camera": cam, "license": "CC0-1.0",
            "license_url": "https://creativecommons.org/publicdomain/zero/1.0/",
            "source_title": "File:SqA.webm", "source_url": "https://commons.wikimedia.org/wiki/File:SqA.webm",
        },
    ]
    manifest = {
        "version": 1,
        "license": "CC0-1.0",
        "counts": {"total": 4, "photos": 2, "live_photos": 1, "videos": 1},
        "assets": assets,
    }
    (cc0 / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    return base


class ShowcaseTests(unittest.TestCase):
    def test_command_help_works_without_building(self):
        result = subprocess.run([str(ROOT / "bin/qa"), "shot", "--help"], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("--view", result.stdout)
        self.assertIn("--docs", result.stdout)

    def test_main_help_mentions_qa_shot(self):
        result = subprocess.run([str(ROOT / "bin/qa"), "--help"], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("qa shot", result.stdout)

    @unittest.skipUnless((ROOT / "fixtures/cc0/manifest.json").is_file(),
                         "optional CC0 pack excluded from exported source tarballs")
    def test_manifest_covers_photos_live_photos_and_videos(self):
        manifest = json.loads((ROOT / "fixtures/cc0/manifest.json").read_text())
        counts = manifest["counts"]
        self.assertEqual(counts["total"], 100)
        self.assertGreaterEqual(counts["photos"], 90)
        self.assertGreaterEqual(counts["live_photos"], 4)
        self.assertGreaterEqual(counts["videos"], 4)
        self.assertEqual(len(manifest["assets"]), counts["total"])

    def test_synthetic_exif_app1_is_valid_little_endian_tiff(self):
        showcase = load_showcase()
        minimal_jpg = b"\xff\xd8\xff\xd9"
        injected = showcase.inject_synthetic_exif(minimal_jpg, {
            "make": "FUJIFILM", "model": "X100VI", "lens": "Fujinon 23mm f/2",
            "focal": 23.0, "focal35": 35, "f": 2.8, "shutter": [1, 500], "iso": 160,
        })
        self.assertTrue(injected.startswith(b"\xff\xd8\xff\xe1"))
        seg_len = struct.unpack(">H", injected[4:6])[0]
        self.assertEqual(injected[6:12], b"Exif\x00\x00")
        self.assertEqual(injected[12:16], b"II*\x00")
        self.assertIn(b"FUJIFILM\x00", injected)
        self.assertIn(b"X100VI\x00", injected)
        self.assertIn(b"Fujinon 23mm f/2\x00", injected)
        self.assertEqual(injected[4 + seg_len:], b"\xff\xd9")

    def test_build_showcase_profile_populates_catalog_cache_and_mock_sidecar(self):
        showcase = load_showcase()
        with tempfile.TemporaryDirectory() as tmp:
            root = make_hermetic_root(Path(tmp) / "repo")
            session = Path(tmp) / "session"
            info = showcase.build_showcase_profile(root, session, theme="light", lang="da", auth="connected")
            self.assertEqual(info["assets"], 4)
            self.assertEqual(info["videos"], 1)
            self.assertEqual(info["live_photos"], 1)
            self.assertTrue((session / "mock_sidecar.py").is_file())
            self.assertTrue(os.access(session / "mock_sidecar", os.X_OK))  # what the app runs, for the socket
            self.assertIn('mode = "light"', (session / "home/.local/state/omarchy/current/theme/colors.toml").read_text())
            self.assertEqual((session / "home/.config/omarchy/language").read_text().strip(), "da")

            db_path = session / "data/chitra/catalog.db"
            with closing(sqlite3.connect(db_path)) as db:
                total = db.execute("SELECT COUNT(*) FROM assets WHERE source_id='icloud'").fetchone()[0]
                videos = db.execute(
                    "SELECT COUNT(*) FROM masters WHERE source_id='icloud' AND item_type='video'"
                ).fetchone()[0]
                lives = db.execute(
                    "SELECT COUNT(*) FROM assets WHERE source_id='icloud' AND is_live_photo=1"
                ).fetchone()[0]
                geotagged = db.execute(
                    "SELECT COUNT(*) FROM assets WHERE source_id='icloud' AND latitude IS NOT NULL AND longitude IS NOT NULL"
                ).fetchone()[0]
                video_cache = db.execute("SELECT COUNT(*) FROM cache_entries WHERE tier='video'").fetchone()[0]
                albums = db.execute("SELECT COUNT(*) FROM albums WHERE source_id='icloud' AND kind='album'").fetchone()[0]
                shared_albums = db.execute("SELECT COUNT(*) FROM albums WHERE source_id='icloud_shared'").fetchone()[0]
                display_rel = db.execute("SELECT rel_path FROM cache_entries WHERE tier='display' LIMIT 1").fetchone()[0]

            self.assertEqual(total, 4)
            self.assertEqual(videos, 1)
            self.assertEqual(lives, 1)
            self.assertEqual(geotagged, 4)
            self.assertEqual(video_cache, 2)
            self.assertEqual(albums, 4)
            self.assertEqual(shared_albums, 2)
            display_bytes = (session / "cache/chitra" / display_rel).read_bytes()
            self.assertTrue(display_bytes.startswith(b"\xff\xd8\xff\xe1"))

    def assert_burst(self, db, cache: Path, top: str, frames: int) -> None:
        """One tile for the burst, and every frame with an image of its own, as sync folds them."""
        rows = db.execute("SELECT asset_id, is_hidden, burst_top, media_kinds & 64, burst_flags, capture_epoch_ms "
                          "FROM assets JOIN asset_details USING (source_id, asset_id) "
                          "WHERE burst_id != '' ORDER BY capture_epoch_ms").fetchall()
        self.assertEqual(len(rows), frames)
        self.assertEqual([row[0] for row in rows if row[1] == 0], [top])
        for asset, hidden, is_top, kind, flags, _ in rows:
            self.assertEqual((hidden, is_top, kind, flags), (0, 1, 64, 20) if asset == top else (2, 0, 64, 2))
        self.assertEqual({b[5] - a[5] for a, b in zip(rows, rows[1:])}, {100})
        images = {}
        for tier, key in (("thumb", "m.thumb_checksum"), ("display", "'icloud|' || a.asset_id")):
            paths = db.execute(f"SELECT c.rel_path FROM assets a JOIN masters m USING (source_id, master_id) "
                               f"JOIN cache_entries c ON c.cache_key = {key} AND c.tier = '{tier}' "
                               f"WHERE a.burst_id != ''").fetchall()
            images[tier] = {(cache / path).read_bytes() for path, in paths}
            self.assertEqual(len(images[tier]), frames, tier)

    @unittest.skipUnless((ROOT / "fixtures/cc0/manifest.json").is_file(),
                         "optional CC0 pack excluded from exported source tarballs")
    @unittest.skipUnless(shutil.which("jpegtran"), "the showcase has a burst only with jpegtran")
    def test_the_showcase_burst_is_one_tile_and_its_preset_steps_to_it(self):
        showcase = load_showcase()
        with tempfile.TemporaryDirectory() as tmp:
            session = Path(tmp)
            showcase.build_showcase_profile(ROOT, session, held_deletions=12, recently_deleted=True)
            with closing(sqlite3.connect(session / "data/chitra/catalog.db")) as db:
                top = "cc0-012"
                self.assert_burst(db, session / "cache/chitra", top, 10)
                # No tile more than the pack has, and no frame among the photos to delete.
                self.assertEqual(db.execute("SELECT COUNT(*) FROM assets WHERE source_id = 'icloud' "
                                            "AND is_hidden = 0").fetchone(), (100,))
                self.assertEqual(db.execute("SELECT COUNT(*) FROM pending_deletions JOIN assets "
                                            "USING (source_id, asset_id) WHERE is_hidden != 0").fetchone(), (0,))
                grid = [row[0] for row in db.execute(
                    "SELECT asset_id FROM assets WHERE source_id = 'icloud' AND is_hidden = 0 AND is_deleted = 0 "
                    "ORDER BY capture_epoch_ms DESC")]
            # The tile is as many steps along the grid as the preset takes.
            showcase.build_showcase_profile(ROOT, session / "plain")
            keys = showcase.burst_keys(session / "plain").split()
            self.assertEqual(keys[-1], "Return")
            self.assertEqual(set(keys[:-1]), {"Right"})
            self.assertEqual(grid[0], "cc0-001")
            with closing(sqlite3.connect(session / "plain/data/chitra/catalog.db")) as db:
                plain = [row[0] for row in db.execute(
                    "SELECT asset_id FROM assets WHERE source_id = 'icloud' AND is_hidden = 0 "
                    "ORDER BY capture_epoch_ms DESC")]
            self.assertEqual(plain[len(keys) - 1], top)

    @unittest.skipUnless((ROOT / "fixtures/cc0/manifest.json").is_file(),
                         "optional CC0 pack excluded from exported source tarballs")
    def test_without_jpegtran_the_showcase_has_no_burst(self):
        showcase = load_showcase()
        with tempfile.TemporaryDirectory() as tmp, patch.object(showcase.shutil, "which", lambda _: None):
            showcase.build_showcase_profile(ROOT, Path(tmp))
            with closing(sqlite3.connect(Path(tmp) / "data/chitra/catalog.db")) as db:
                self.assertEqual(db.execute("SELECT COUNT(*), SUM(burst_id != '') FROM assets "
                                            "WHERE source_id = 'icloud'").fetchone(), (100, 0))
            with self.assertRaisesRegex(RuntimeError, "jpegtran"):
                showcase.capture_shot(ROOT, Path("chitra"), Path(tmp) / "burst.png", view="burst")

    @unittest.skipUnless((ROOT / "fixtures/cc0/manifest.json").is_file(),
                         "optional CC0 pack excluded from exported source tarballs")
    @unittest.skipUnless(shutil.which("jpegtran"), "the sample library has a burst only with jpegtran")
    def test_the_sample_library_has_a_burst(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "demo"
            subprocess.run([sys.executable, str(ROOT / "tools/demo/build_demo.py"), str(out)],
                           check=True, capture_output=True)
            with closing(sqlite3.connect(out / "catalog.db")) as db:
                top, = db.execute("SELECT asset_id FROM assets WHERE burst_top").fetchone()
                # Cache entries are relative to the cache folder, whose demo/ is the media folder.
                db.execute("UPDATE cache_entries SET rel_path = replace(rel_path, 'demo/', 'media/')")
                self.assert_burst(db, out, top, 6)
                self.assertEqual(db.execute("SELECT COUNT(*) FROM assets WHERE is_hidden = 0").fetchone()[0],
                                 len(json.loads((out / "manifest.json").read_text())["assets"]))
                self.assertEqual(db.execute("SELECT COUNT(*) FROM cache_entries WHERE tier = 'original' "
                                            "AND rel_path LIKE 'media/%.jpg' AND cache_key LIKE 'demoor%'").fetchone()[0],
                                 db.execute("SELECT COUNT(*) FROM masters WHERE item_type = 'image'").fetchone()[0])
            added = sum(p.stat().st_size for p in (out / "media").glob("*-*-?.jpg") if p.stem.startswith("demo-"))
            self.assertLess(added, 1_000_000)

    def test_the_proposal_preset_proposes_photos_of_the_showcase_on_a_private_bus(self):
        showcase = load_showcase()
        with tempfile.TemporaryDirectory() as tmp:
            root = make_hermetic_root(Path(tmp) / "repo")
            session = Path(tmp) / "session"
            showcase.build_showcase_profile(root, session)
            self.assertEqual(showcase.launch_command(root, Path("chitra"), session), ["chitra"])
            command = showcase.launch_command(root, Path("chitra"), session, proposal=2)
            self.assertEqual(command[0], "dbus-run-session")
            self.assertEqual(command[4:8], ["chitra", "propose", "album", "Golden Hour"])
            with closing(sqlite3.connect(session / "data/chitra/catalog.db")) as db:
                known = {row[0] for row in db.execute("SELECT asset_id FROM assets")}
            self.assertEqual(len(command[8:]), 2)
            self.assertLessEqual(set(command[8:]), known)

    def test_docs_makes_every_screenshot_of_the_readme_and_the_guide(self):
        showcase = load_showcase()
        with patch.object(showcase, "capture_shot") as capture:
            showcase.capture_docs_bundle(ROOT, Path("/bin/true"), ROOT / "docs")
        made = {call.args[2].name for call in capture.call_args_list}
        pages = [ROOT / "README.md", *(ROOT / "docs/guide").glob("*.md")]
        shown = {name for page in pages for name in re.findall(r"/(screenshot[\w-]*\.png)", page.read_text())}
        self.assertEqual(shown | {"social-preview.png"}, made)

    def test_the_deleted_preset_moves_photos_to_recently_deleted_and_no_other_does(self):
        showcase = load_showcase()
        self.assertEqual(showcase.VIEW_PRESETS["deleted"]["view"], "deleted")
        with tempfile.TemporaryDirectory() as tmp:
            root = make_hermetic_root(Path(tmp) / "repo")
            counts = {}
            for name, flag in (("plain", False), ("deleted", True)):
                session = Path(tmp) / name
                showcase.build_showcase_profile(root, session, recently_deleted=flag)
                with closing(sqlite3.connect(session / "data/chitra/catalog.db")) as db:
                    counts[name] = db.execute(
                        "SELECT COUNT(*), SUM(is_deleted), SUM(in_recently_deleted), SUM(expunge_epoch_ms > 0) "
                        "FROM assets WHERE source_id='icloud'").fetchone()
            self.assertEqual(counts["plain"], (4, 0, 0, 0))
            self.assertEqual(counts["deleted"], (4, 1, 1, 1))

    def test_mock_sidecar_handles_fetch_assets_ready_and_failed(self):
        showcase = load_showcase()
        with tempfile.TemporaryDirectory() as tmp:
            root = make_hermetic_root(Path(tmp) / "repo")
            session = Path(tmp) / "session"
            showcase.build_showcase_profile(root, session, auth="connected")
            db_path = session / "data/chitra/catalog.db"
            cache_root = session / "cache/chitra"
            commands = [
                {"id": 1, "cmd": "hello", "protocol": 6, "icloud_writes": True},
                {"id": 2, "cmd": "auth_resume"},
                {"id": 3, "cmd": "sync_start", "mode": "incremental"},
                {"id": 4, "cmd": "fetch_assets", "tier": "original",
                 "asset_ids": ["cc0-001", "cc0-004", "shared-weekend-01", "missing-999"]},
                {"id": 5, "cmd": "fetch_assets", "tier": "video", "asset_ids": ["cc0-001", "cc0-003"]},
                {"id": 6, "cmd": "fetch_assets", "tier": "preview_source", "asset_ids": ["cc0-001"]},
                {"id": 7, "cmd": "shutdown"},
            ]
            # As tests/standin_server.py runs it for each client of the app's socket.
            proc = subprocess.run(
                [str(session / "mock_sidecar.py"), "serve", "--db", str(db_path),
                 "--cache-dir", str(cache_root), "--session-dir", str(session / "data/chitra/icloud-session")],
                input="\n".join(json.dumps(c) for c in commands) + "\n",
                capture_output=True, text=True, check=True,
            )
            events = [json.loads(line) for line in proc.stdout.splitlines() if line.strip()]
            ready = {(e["tier"], e["asset_id"]): e for e in events if e.get("event") == "asset_ready"}
            failed = {(e["tier"], e["asset_id"]): e for e in events if e.get("event") == "asset_failed"}

            self.assertIn(("original", "cc0-001"), ready)
            self.assertEqual(ready[("original", "cc0-001")]["source_id"], "icloud")
            self.assertTrue((cache_root / ready[("original", "cc0-001")]["rel_path"]).is_file())
            self.assertIn(("original", "cc0-004"), ready)
            self.assertTrue(ready[("original", "cc0-004")]["rel_path"].endswith(".mp4"))
            self.assertIn(("original", "shared-weekend-01"), ready)
            self.assertEqual(ready[("original", "shared-weekend-01")]["source_id"], "icloud_shared")
            self.assertTrue((cache_root / ready[("original", "shared-weekend-01")]["rel_path"]).is_file())
            self.assertIn(("original", "missing-999"), failed)
            self.assertIn(("video", "cc0-003"), ready)
            self.assertIn(("video", "cc0-001"), failed)
            self.assertIn(("preview_source", "cc0-001"), ready)
            ps = ready[("preview_source", "cc0-001")]
            self.assertTrue(ps["cache_key"].startswith("cc0th_"))
            expected_digest = hashlib.sha256(ps["cache_key"].encode("utf-8")).hexdigest()
            self.assertEqual(ps["rel_path"],
                             f"preview-sources/{expected_digest[:2]}/{expected_digest[2:4]}/{expected_digest}.jpg")
            self.assertTrue((cache_root / ps["rel_path"]).is_file())
            self.assertTrue(any(e.get("event") == "sync_progress" and e.get("phase") == "idle" for e in events))
            self.assertTrue(any(e.get("event") == "shutdown" and e.get("ok") is True for e in events))

    def test_overlay_cc0_pool_matches_display_with_primary_thumb_variant(self):
        showcase = load_showcase()
        with tempfile.TemporaryDirectory() as tmp:
            root = make_hermetic_root(Path(tmp) / "repo")
            cache = Path(tmp) / "cache"
            for rel in ("thumbs/pool/4x3-0.jpg", "thumbs/pool/4x3-1.jpg",
                        "thumbs/pool/3x4-0.jpg", "thumbs/pool/1x1-0.jpg",
                        "display/pool/4x3.jpg", "display/pool/3x4.jpg"):
                p = cache / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(b"placeholder")
            replaced = showcase.overlay_cc0_pool(root, cache)
            self.assertEqual(replaced, 6)
            # Primary thumb variant 0 and display image for the same aspect must pick the same photo.
            thumb_4x3 = (cache / "thumbs/pool/4x3-0.jpg").read_bytes()
            display_4x3 = (cache / "display/pool/4x3.jpg").read_bytes()
            self.assertIn(b"LANDA", thumb_4x3)
            self.assertIn(b"LANDA", display_4x3)
            self.assertTrue(display_4x3.startswith(b"\xff\xd8\xff\xe1"))
            # Variant 1 picks the next landscape photo for grid variety.
            self.assertIn(b"LANDB", (cache / "thumbs/pool/4x3-1.jpg").read_bytes())

    def test_offscreen_env_pins_qt_scale_and_software_backend(self):
        showcase = load_showcase()
        with tempfile.TemporaryDirectory() as tmp:
            session = Path(tmp)
            inherited = {
                "PATH": "/usr/bin",
                "WAYLAND_DISPLAY": "wayland-0",
                "QT_SCALE_FACTOR": "2",
                "QT_QUICK_BACKEND": "rhi",
                "QSG_RHI_BACKEND": "vulkan",
                "QML_IMPORT_TRACE": "1",
                "CHITRA_OFFLINE": "1",
            }
            off = showcase.showcase_environment(session, inherited, offscreen=True)
            self.assertEqual(off["QT_QPA_PLATFORM"], "offscreen")
            self.assertEqual(off["QT_QUICK_BACKEND"], "software")
            self.assertEqual(off["QT_SCALE_FACTOR"], "1")
            # No shot sets the index up by itself, or leaves it running after the app (#641).
            self.assertEqual((off["CHITRA_SEARCH_INDEX"], off["CHITRA_WORK_AFTER_CLOSE"]), ("manual", "0"))
            self.assertNotIn("QSG_RHI_BACKEND", off)
            self.assertNotIn("QML_IMPORT_TRACE", off)

            desk = showcase.showcase_environment(session, inherited, offscreen=False)
            self.assertEqual(desk["QT_SCALE_FACTOR"], "2")
            self.assertEqual(desk["WAYLAND_DISPLAY"], "wayland-0")
            self.assertNotIn("QT_QPA_PLATFORM", desk)

    def test_search_presets_answer_with_photos_of_the_library(self):
        showcase = load_showcase()
        with tempfile.TemporaryDirectory() as tmp:
            for name in ("search", "search-person", "search-best", "similar", "search-no-index"):
                session = Path(tmp) / name
                showcase.build_showcase_profile(ROOT, session)
                found = showcase.VIEW_PRESETS[name].get("found")
                env = showcase.stage_search(ROOT, session, found)
                self.assertEqual((session / "data/chitra/index.db").exists(), found is not None)
                if found is None:
                    self.assertEqual(env, {})
                    continue
                run = subprocess.run([*shlex.split(env["CHITRA_INDEX_WORKER"]), "embed", "--serve"], input='{"text": "dogs"}\n',
                                     capture_output=True, text=True, timeout=30)
                self.assertEqual(json.loads(run.stdout)["model"], "fake")
                ids = [f"cc0-{number:03d}" for number in found]
                with closing(sqlite3.connect(session / "data/chitra/index.db")) as db:  # what the app ranks itself
                    self.assertEqual([row[0] for row in db.execute("SELECT asset_id FROM embeddings ORDER BY rowid")], ids)
                    if name == "search-person":
                        self.assertEqual({row[0] for row in db.execute("SELECT asset_id FROM faces JOIN face_photos ON id = photo")}, set(ids))
                with closing(sqlite3.connect(session / "data/chitra/catalog.db")) as db:
                    known = {row[0] for row in db.execute("SELECT asset_id FROM assets WHERE is_deleted = 0 AND is_hidden = 0")}
                self.assertLessEqual(set(ids), known)

    def test_people_presets_have_faces_and_numbers(self):
        showcase = load_showcase()
        with tempfile.TemporaryDirectory() as tmp:
            session = Path(tmp)
            showcase.build_showcase_profile(ROOT, session)
            self.assertNotIn("CHITRA_INDEX_WORKER", showcase.stage_people(ROOT, session))  # the app counts by itself
            with closing(sqlite3.connect(session / "data/chitra/catalog.db")) as db:
                self.assertEqual(db.execute("SELECT COUNT(*) FROM people").fetchone(), (8,))
                crops = db.execute("SELECT COUNT(*) FROM face_crops").fetchone()[0]
            with closing(sqlite3.connect(session / "data/chitra/index.db")) as db:
                counts = [row[0] for row in db.execute("SELECT COUNT(*) FROM faces GROUP BY n ORDER BY n")]
                self.assertEqual((counts, db.execute("SELECT COUNT(*) FROM face_photos").fetchone()), ([41, 34, 22, 17, 12, 9, 6], (96,)))
                self.assertEqual(db.execute("SELECT COUNT(*) FROM face_crops").fetchone(), (crops,))
            self.assertEqual(len(list((session / "cache/chitra/faces").rglob("*.jpg"))), crops)

    def test_info_preset_has_something_for_each_section(self):
        showcase = load_showcase()
        with tempfile.TemporaryDirectory() as tmp:
            session = Path(tmp)
            showcase.build_showcase_profile(ROOT, session)
            showcase.stage_people(ROOT, session)
            showcase.stage_details(session)
            with closing(sqlite3.connect(session / "data/chitra/catalog.db")) as db:
                newest, day = db.execute("SELECT asset_id, local_day FROM assets WHERE source_id = 'icloud' "
                                         "ORDER BY capture_epoch_ms DESC LIMIT 1").fetchone()
                days = [row[0] for row in db.execute("SELECT local_day FROM assets JOIN asset_towns ON asset_row = assets.rowid")]
                self.assertGreater(days.count(day), 1)
                self.assertGreater(len({other // 10000 for other in days}), 2)
                self.assertEqual(db.execute("SELECT asset_id FROM asset_details WHERE direction IS NOT NULL").fetchall(), [(newest,)])
                self.assertEqual(db.execute("SELECT asset_id FROM asset_contributors JOIN assets ON assets.rowid = asset_row").fetchall(), [(newest,)])
            with closing(sqlite3.connect(session / "data/chitra/index.db")) as db:
                self.assertEqual(db.execute("SELECT asset_id, COUNT(*) FROM face_names JOIN face_photos ON id = photo GROUP BY 1").fetchall(),
                                 [(newest, 2)])
                self.assertEqual(db.execute("SELECT asset_id FROM ocr JOIN ocr_text ON ocr_text.rowid = ocr.id").fetchall(), [(newest,)])

    def test_capture_shot_does_not_reuse_stale_output_png(self):
        showcase = load_showcase()
        with tempfile.TemporaryDirectory() as tmp:
            root = make_hermetic_root(Path(tmp) / "repo")
            noop_bin = Path(tmp) / "noop_chitra"
            noop_bin.write_text("#!/bin/sh\nexit 0\n")
            noop_bin.chmod(0o755)
            existing = Path(tmp) / "docs/screenshot.png"
            existing.parent.mkdir(parents=True)
            existing.write_bytes(b"stale-png-bytes")

            with self.assertRaises(RuntimeError) as ctx:
                showcase.capture_shot(root, noop_bin, existing, view="grid")
            self.assertIn("not written", str(ctx.exception))
            self.assertEqual(existing.read_bytes(), b"stale-png-bytes")

    def test_ensure_binary_builds_even_when_the_binary_exists(self):
        showcase = load_showcase()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "build").mkdir()
            (root / "build/CMakeCache.txt").write_text("# cached\n")
            (root / "build/chitra").write_bytes(b"old-binary")
            with patch.object(showcase.subprocess, "run") as mock_run:
                result = showcase.ensure_binary(root)
            self.assertEqual(result, root / "build/chitra")
            mock_run.assert_called_once_with([str(root / "bin/build"), "chitra"], check=True)

    def test_qa_bundle_rejects_blank_png_and_accepts_rich_renders(self):
        showcase = load_showcase()
        sys.path.insert(0, str(ROOT / "scripts"))
        import qa_smoke

        with tempfile.TemporaryDirectory() as tmp:
            out_dir = Path(tmp)
            def write_blank(root, binary, output_png, **kwargs):
                qa_smoke.write_solid_png(output_png, 1280, 800, (0x1e, 0x1e, 0x2e))
                return output_png

            with patch.object(showcase, "capture_shot", side_effect=write_blank):
                with self.assertRaises(RuntimeError) as ctx:
                    showcase.capture_qa_bundle(ROOT, Path("/bin/true"), out_dir)
                self.assertIn("failed content check", str(ctx.exception))


if __name__ == "__main__":
    unittest.main()
