"""The interactive preview launches the real app in a disposable synthetic profile."""
import importlib.util
from contextlib import closing
import json
import os
from pathlib import Path
import sqlite3
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]


def load_preview():
    spec = importlib.util.spec_from_file_location('qa_try', ROOT / 'scripts/qa_try.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class PreviewTests(unittest.TestCase):
    def setUp(self):
        personal = tempfile.TemporaryDirectory()
        self.addCleanup(personal.cleanup)
        self.personal = Path(personal.name)
        home = patch.dict(os.environ, {'HOME': str(self.personal)})
        home.start()
        self.addCleanup(home.stop)

    def test_command_is_available_without_building_or_opening_a_window(self):
        result = subprocess.run([str(ROOT / 'bin/qa'), 'try', '--help'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('synthetic', result.stdout.lower())

    def test_main_help_points_to_the_optional_preview(self):
        result = subprocess.run([str(ROOT / 'bin/qa'), '--help'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('qa try', result.stdout)

    def test_environment_isolates_storage_and_disables_real_sync(self):
        preview = load_preview()
        with tempfile.TemporaryDirectory() as tmp:
            session = Path(tmp)
            env = preview.preview_environment(session, {
                'HOME': '/personal', 'XDG_DATA_HOME': '/personal/data',
                'WAYLAND_DISPLAY': 'wayland-test', 'XDG_RUNTIME_DIR': '/run/user/test',
                'DBUS_SESSION_BUS_ADDRESS': 'unix:path=/run/user/test/bus',
                'CHITRA_SYNC_BIN': '/personal/real-sync', 'CHITRA_ICLOUD_WRITES': '1',
                'CHITRA_BASEMAP_PATH': '/personal/world.cbm',
                'CHITRA_BENCH': 'full', 'OMARCHY_LOOK_SCREENSHOT': '/personal/shot.png',
            })
            for name in ('HOME', 'XDG_DATA_HOME', 'XDG_CACHE_HOME', 'XDG_CONFIG_HOME', 'XDG_STATE_HOME'):
                self.assertTrue(Path(env[name]).is_relative_to(session), (name, env[name]))
            self.assertEqual(env['WAYLAND_DISPLAY'], 'wayland-test')
            self.assertEqual(env['XDG_RUNTIME_DIR'], '/run/user/test')
            self.assertEqual(env['DBUS_SESSION_BUS_ADDRESS'], 'unix:path=/run/user/test/bus')
            self.assertEqual(env['CHITRA_SYNC_BIN'], '/usr/bin/false')
            self.assertEqual(env['CHITRA_OFFLINE'], '1')
            self.assertEqual(env['CHITRA_SYSTEMCTL'], '/usr/bin/true')
            self.assertEqual(env['CHITRA_ICLOUD_WRITES'], '0')
            self.assertNotIn('CHITRA_BASEMAP_PATH', env)
            self.assertNotIn('CHITRA_BENCH', env)
            self.assertNotIn('OMARCHY_LOOK_SCREENSHOT', env)

    def make_binaries(self, root):
        (root / 'scripts').mkdir()
        shutil.copy2(ROOT / 'scripts/qa_try.py', root / 'scripts/qa_try.py')
        build = root / 'build'
        build.mkdir()
        app = build / 'chitra'
        app.write_text('''#!/usr/bin/python3
import json, os
from pathlib import Path
Path(os.environ['HOME'], 'observed.json').write_text(json.dumps({
    'home': os.environ['HOME'], 'data': os.environ['XDG_DATA_HOME'],
    'sync': os.environ['CHITRA_SYNC_BIN'], 'binary': __file__,
}))
''')
        app.chmod(0o755)
        generator = build / 'chitra_bench_fixture'
        generator.write_text('''#!/usr/bin/python3
import argparse, json, sqlite3
from pathlib import Path
p=argparse.ArgumentParser()
p.add_argument('--count', type=int); p.add_argument('--data-dir'); p.add_argument('--cache-dir')
a=p.parse_args()
data=Path(a.data_dir); data.mkdir(parents=True)
Path(a.cache_dir).mkdir(parents=True)
with sqlite3.connect(data/'catalog.db') as db:
    db.execute('CREATE TABLE assets (source_id TEXT, asset_id TEXT, latitude REAL, longitude REAL)')
    db.executemany('INSERT INTO assets VALUES (?, ?, NULL, NULL)', [('icloud', str(i)) for i in range(a.count)])
print(json.dumps({'assets': a.count}))
''')
        generator.chmod(0o755)

    def test_prepared_build_is_frozen_relaunchable_and_has_places(self):
        preview = load_preview()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.make_binaries(root)
            identity = {'branch': 'feat/example', 'commit': 'abc123', 'dirty': True}
            with patch.object(preview, 'build'), patch.object(preview, 'source_identity', return_value=identity):
                session = preview.prepare(root, 100)
            manifest = json.loads((session / 'preview.json').read_text())
            self.assertEqual(manifest['source'], identity)
            self.assertEqual(manifest['requested_assets'], 100)
            with closing(sqlite3.connect(session / 'data/chitra/catalog.db')) as db:
                points = db.execute('SELECT latitude, longitude FROM assets ORDER BY asset_id').fetchall()
            self.assertEqual(len(points), 100)
            self.assertTrue(all(-85 <= lat <= 85 and -180 <= lon <= 180 for lat, lon in points))
            self.assertGreater(len(set(points)), 8)
            # Subsequent rebuilds must not silently change the build the owner was handed.
            (root / 'build/chitra').write_text('new, unexecutable build')
            result = subprocess.run([str(session / 'launch')], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            observed = json.loads((session / 'home/observed.json').read_text())
            self.assertEqual(observed['home'], str(session / 'home'))
            self.assertEqual(observed['data'], str(session / 'data'))
            self.assertEqual(observed['sync'], '/usr/bin/false')
            self.assertTrue(Path(observed['binary']).is_relative_to(session))

    def test_each_preview_gets_a_fresh_profile(self):
        preview = load_preview()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.make_binaries(root)
            with patch.object(preview, 'build'), patch.object(preview, 'source_identity', return_value={}):
                first = preview.prepare(root, 10)
                (first / 'data/chitra/settings.ini').write_text('owner trial settings')
                second = preview.prepare(root, 10)
            self.assertNotEqual(first, second)
            self.assertFalse((second / 'data/chitra/settings.ini').exists())
            self.assertEqual((first / 'data/chitra/settings.ini').read_text(), 'owner trial settings')

    def test_launch_failure_is_reported(self):
        preview = load_preview()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.make_binaries(root)
            (root / 'build/chitra').write_text('#!/bin/sh\nexit 7\n')
            with patch.object(preview, 'build'), patch.object(preview, 'source_identity', return_value={}):
                session = preview.prepare(root, 10)
            self.assertEqual(preview.launch(session), 7)

    def test_appearance_is_a_private_copy(self):
        preview = load_preview()
        relative = Path('.local/state/omarchy/current/theme/colors.toml')
        original = self.personal / relative
        original.parent.mkdir(parents=True)
        original.write_text('mode = "light"')
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.make_binaries(root)
            with patch.object(preview, 'build'), patch.object(preview, 'source_identity', return_value={}):
                session = preview.prepare(root, 10)
            copied = session / 'home' / relative
            self.assertEqual(copied.read_text(), original.read_text())
            self.assertFalse(copied.is_symlink())
            copied.write_text('mode = "dark"')
            self.assertEqual(original.read_text(), 'mode = "light"')

    def test_generator_failure_does_not_offer_a_partial_preview(self):
        preview = load_preview()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.make_binaries(root)
            (root / 'build/chitra_bench_fixture').write_text('#!/bin/sh\nexit 3\n')
            with patch.object(preview, 'build'), self.assertRaises(subprocess.CalledProcessError):
                preview.prepare(root, 10)
            sessions = list((root / 'build/qa').glob('try-*'))
            self.assertEqual(len(sessions), 1)
            self.assertFalse((sessions[0] / 'launch').exists())
            self.assertFalse((sessions[0] / 'preview.json').exists())

    def test_invalid_count_stops_before_building(self):
        result = subprocess.run([str(ROOT / 'bin/qa'), 'try', '--count', '0', '--prepare-only'],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 2)
        self.assertIn('positive', result.stderr)

    def test_showcase_preview_uses_cc0_catalog_and_mock_sidecar(self):
        import hashlib
        preview = load_preview()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.make_binaries(root)
            shutil.copy2(ROOT / 'scripts/qa_showcase.py', root / 'scripts/qa_showcase.py')
            (root / 'share').symlink_to(ROOT / 'share')
            (root / 'sync').symlink_to(ROOT / 'sync')
            # A tiny hermetic CC0 fixture keeps this test independent of the real pack.
            cc0 = root / 'fixtures/cc0'
            cc0.mkdir(parents=True)
            jpg = b'\xff\xd8\xff\xe0\x00\x06TEST\x00\x00\xff\xd9'
            (cc0 / '001-sample.jpg').write_bytes(jpg)
            (cc0 / 'manifest.json').write_text(json.dumps({
                'version': 1, 'license': 'CC0-1.0',
                'counts': {'total': 1, 'photos': 1, 'live_photos': 0, 'videos': 0},
                'assets': [{
                    'id': '001-sample', 'kind': 'photo', 'file': '001-sample.jpg',
                    'sha256': hashlib.sha256(jpg).hexdigest(), 'bytes': len(jpg),
                    'width': 800, 'height': 600, 'featured': True, 'album': 'Swiss Alps',
                    'favorite': True, 'shared_library': False,
                    'capture_iso': '2026-05-24T12:00:00+02:00', 'capture_epoch_ms': 1779616800000,
                    'tz_offset_sec': 7200, 'local_day': 20260524,
                    'latitude': 47.0502, 'longitude': 8.3093, 'place': 'Lucerne, Switzerland',
                    'camera': {'make': 'Apple', 'model': 'iPhone 16 Pro', 'lens': '24mm',
                               'focal': 6.77, 'focal35': 24, 'f': 1.78, 'shutter': [1, 500], 'iso': 64},
                    'license': 'CC0-1.0', 'license_url': 'https://creativecommons.org/publicdomain/zero/1.0/',
                    'source_title': 'File:Sample.jpg', 'source_url': 'https://commons.wikimedia.org/wiki/File:Sample.jpg',
                }],
            }))
            identity = {'branch': 'feat/cc0', 'commit': 'def456', 'dirty': False}
            with patch.object(preview, 'build'), patch.object(preview, 'source_identity', return_value=identity):
                session = preview.prepare(root, 65000, showcase=True)
            manifest = json.loads((session / 'preview.json').read_text())
            self.assertEqual(manifest['mode'], 'showcase')
            self.assertEqual(manifest['requested_assets'], 1)
            result = subprocess.run([str(session / 'launch')], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            observed = json.loads((session / 'home/observed.json').read_text())
            self.assertEqual(observed['sync'], str(session / 'mock_sidecar.py'))


if __name__ == '__main__':
    unittest.main()
