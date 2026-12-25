#!/usr/bin/env python3
"""Prepare an optional, native Chitra preview with a private synthetic library."""
import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def preview_environment(session: Path, inherited: dict[str, str]) -> dict[str, str]:
    # Keep the actual desktop/display, but discard settings that could redirect
    # this app to real sync or automated benchmark scenarios.
    env = {key: value for key, value in inherited.items()
           if not key.startswith(('CHITRA_', 'OMARCHY_LOOK_'))}
    for key, directory in {'HOME': 'home', 'XDG_DATA_HOME': 'data', 'XDG_CACHE_HOME': 'cache',
                           'XDG_CONFIG_HOME': 'config', 'XDG_STATE_HOME': 'state'}.items():
        env[key] = str(session / directory)
    env.update(CHITRA_OFFLINE='1', CHITRA_SYNC_BIN='/usr/bin/false',
               CHITRA_ICLOUD_WRITES='0', CHITRA_SEARCH_INDEX='manual',
               CHITRA_SYSTEMCTL='/usr/bin/true')  # never the user's own systemd
    return env


def build(root: Path, *, targets: tuple[str, ...] = ('chitra', 'chitra_bench_fixture')) -> None:
    directory = root / 'build'
    directory.mkdir(exist_ok=True)
    log = directory / 'qa-try-build.log'
    print(f'Building this checkout (log: {log})', flush=True)
    with log.open('w') as output:
        subprocess.run(['cmake', '-S', str(root), '-B', str(directory), '-DCMAKE_BUILD_TYPE=Release'],
                       stdout=output, stderr=subprocess.STDOUT, check=True)
        subprocess.run(['cmake', '--build', str(directory), '--target', *targets,
                        '-j', str(min(os.cpu_count() or 2, 8))],
                       stdout=output, stderr=subprocess.STDOUT, check=True)


def source_identity(root: Path) -> dict:
    def git(*args):
        return subprocess.check_output(['git', *args], cwd=root, text=True).strip()
    return {'branch': git('branch', '--show-current'), 'commit': git('rev-parse', 'HEAD'),
            'dirty': bool(git('status', '--porcelain'))}


def add_places(catalog: Path) -> None:
    # This augments only the private preview. Do not change the shared benchmark
    # fixture or its hash: its workload and baseline remain independent.
    places = [(37.775, -122.42), (35.68, 139.69), (51.51, -0.13), (55.68, 12.57),
              (-33.87, 151.21), (-23.55, -46.63), (19.08, 72.88), (1.35, 103.82)]
    with closing(sqlite3.connect(catalog)) as db, db:
        assets = db.execute('SELECT source_id, asset_id FROM assets ORDER BY source_id, asset_id').fetchall()
        updates = []
        for i, (source, asset) in enumerate(assets):
            lat, lon = places[0 if i < len(assets) * 0.75 else 1 + i % 7]
            updates.append((lat + (i % 31) * 0.005, lon + (i % 37) * 0.005, source, asset))
        db.executemany('UPDATE assets SET latitude=?, longitude=? WHERE source_id=? AND asset_id=?', updates)


def _load_showcase():
    scripts_dir = str(Path(__file__).resolve().parent)
    if scripts_dir not in sys.path:
        sys.path.insert(0, scripts_dir)
    import qa_showcase
    return qa_showcase


def prepare(root: Path, count: int, *, showcase: bool = False) -> Path:
    if showcase:
        build(root, targets=('chitra',))
    else:
        build(root)
    parent = root / 'build/qa'
    parent.mkdir(parents=True, exist_ok=True)
    session = Path(tempfile.mkdtemp(prefix='try-', dir=parent))
    print(f'Synthetic preview profile: {session}', flush=True)
    (session / 'app').mkdir()
    if showcase:
        qa_showcase = _load_showcase()
        fixture_info = qa_showcase.build_showcase_profile(
            root, session, theme='host', lang='host', auth='connected'
        )
        manifest = {
            'source': source_identity(root),
            'mode': 'showcase',
            'requested_assets': fixture_info['assets'],
            'fixture': fixture_info,
        }
    else:
        for directory in ('home', 'data', 'cache', 'config', 'state'):
            (session / directory).mkdir()
        # Copy appearance only; the owner's settings, library, cache and session are
        # never copied or linked. A preview cannot write back through theme symlinks.
        personal_home = Path.home()
        for relative in ('.local/state/omarchy/current/theme/colors.toml', '.config/omarchy/language'):
            source = personal_home / relative
            if source.is_file():
                destination = session / 'home' / relative
                destination.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(source, destination)
        env = preview_environment(session, os.environ)
        with (session / 'generator.log').open('w') as log:
            generated = subprocess.run([str(root / 'build/chitra_bench_fixture'), '--count', str(count),
                                        '--data-dir', str(session / 'data/chitra'),
                                        '--cache-dir', str(session / 'cache/chitra')],
                                       env=env, stdout=subprocess.PIPE, stderr=log, text=True, check=True)
            log.write(generated.stdout)
        add_places(session / 'data/chitra/catalog.db')
        fixture_info = json.loads(generated.stdout)
        if (root / 'fixtures/cc0/manifest.json').is_file():
            replaced = _load_showcase().overlay_cc0_pool(root, session / 'cache/chitra')
            if replaced:
                fixture_info['cc0_pool_files'] = replaced
        manifest = {'source': source_identity(root), 'mode': 'scale',
                    'requested_assets': count, 'fixture': fixture_info}
    shutil.copy2(root / 'build/chitra', session / 'app/chitra')
    (session / 'preview.json').write_text(json.dumps(manifest, indent=2) + '\n')
    launcher = session / 'launch'
    launcher.write_text('#!/usr/bin/env python3\nimport sys\nfrom pathlib import Path\n'
                        f'sys.path.insert(0, {str(root / "scripts")!r})\n'
                        'from qa_try import launch\n'
                        'raise SystemExit(launch(Path(__file__).resolve().parent))\n')
    launcher.chmod(0o700)
    return session


def launch(session: Path) -> int:
    print(f'Opening synthetic Chitra. Logs: {session / "app.log"}', flush=True)
    manifest_path = session / 'preview.json'
    mode = json.loads(manifest_path.read_text()).get('mode', 'scale') if manifest_path.is_file() else 'scale'
    if mode == 'showcase':
        env = _load_showcase().showcase_environment(session, os.environ, auth='connected', offscreen=False)
    else:
        env = preview_environment(session, os.environ)
    with (session / 'app.log').open('a') as log:
        result = subprocess.run([str(session / 'app/chitra')], cwd=session,
                                env=env,
                                stdout=log, stderr=subprocess.STDOUT)
    if result.returncode:
        print(f'Preview exited with {result.returncode}; inspect {session / "app.log"}', file=sys.stderr)
    return result.returncode


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(prog="bin/qa try", description=__doc__)
    parser.add_argument('--count', type=int, default=65000, help='Synthetic library size for scale mode (default: 65000)')
    parser.add_argument('--showcase', action='store_true',
                        help='Use the curated 100-item CC0 showcase library (with playable videos, Live Photos, EXIF and mock connected sidecar)')
    parser.add_argument('--prepare-only', action='store_true', help='Prepare a build/profile and print its launcher without opening a window')
    args = parser.parse_args(argv)
    if not args.showcase and args.count <= 0:
        parser.error('--count must be positive')
    try:
        session = prepare(ROOT, args.count, showcase=args.showcase)
        manifest = json.loads((session / 'preview.json').read_text())
        source = manifest['source']
        print(f'Build: {source["branch"]} @ {source["commit"][:12]} (dirty: {source["dirty"]})')
        print(f'Relaunch this build/profile: {session / "launch"}')
        if args.showcase:
            print('Try Photos, Years/Months, Favorites, Albums, Info (I), Places (P), videos and Live Photos (Shift+Space). Mock local sidecar only.')
        else:
            print('Try Photos, Favorites, albums and P for Places. This preview has no real iCloud sidecar.')
        print('This is an optional human preview, not a QA pass or merge approval.', flush=True)
        return 0 if args.prepare_only else launch(session)
    except (OSError, subprocess.CalledProcessError, sqlite3.Error, ValueError) as error:
        print(f'Cannot prepare/open preview: {error}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
