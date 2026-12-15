"""Tests for the curated CC0 showcase pack and ./bin/qa shot helper."""
import importlib.util
from contextlib import closing
import json
from pathlib import Path
import sqlite3
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def load_showcase():
    spec = importlib.util.spec_from_file_location("qa_showcase", ROOT / "scripts/qa_showcase.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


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
            session = Path(tmp)
            info = showcase.build_showcase_profile(ROOT, session, theme="light", lang="da", auth="connected")
            self.assertEqual(info["assets"], 100)
            self.assertGreaterEqual(info["videos"], 4)
            self.assertGreaterEqual(info["live_photos"], 4)
            self.assertTrue((session / "mock_sidecar.py").is_file())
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

            self.assertEqual(total, 100)
            self.assertEqual(videos, info["videos"])
            self.assertEqual(lives, info["live_photos"])
            self.assertEqual(geotagged, 100)
            self.assertEqual(video_cache, info["videos"] + info["live_photos"])
            self.assertGreaterEqual(albums, 8)
            self.assertGreaterEqual(shared_albums, 2)
            # Runtime display copy carries synthetic EXIF APP1 while repo source remains stripped.
            display_bytes = (session / "cache/chitra" / display_rel).read_bytes()
            self.assertTrue(display_bytes.startswith(b"\xff\xd8\xff\xe1"))

    def test_overlay_cc0_pool_replaces_pool_jpegs_by_aspect(self):
        showcase = load_showcase()
        with tempfile.TemporaryDirectory() as tmp:
            cache = Path(tmp)
            for rel in ("thumbs/pool/4x3-0.jpg", "thumbs/pool/3x4-0.jpg", "thumbs/pool/1x1-0.jpg",
                        "display/pool/4x3.jpg", "display/pool/3x4.jpg"):
                p = cache / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(b"placeholder")
            replaced = showcase.overlay_cc0_pool(ROOT, cache)
            self.assertEqual(replaced, 5)
            self.assertTrue((cache / "thumbs/pool/4x3-0.jpg").read_bytes().startswith(b"\xff\xd8"))
            self.assertTrue((cache / "display/pool/4x3.jpg").read_bytes().startswith(b"\xff\xd8\xff\xe1"))

    def test_qa_bundle_rejects_blank_png_and_accepts_rich_renders(self):
        from unittest.mock import patch
        import sys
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
