"""Publication checks use disposable repositories and made-up account data."""
import importlib.util
import json
import marshal
from pathlib import Path
import subprocess
import sys
import tempfile
import tomllib
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("publication_check", ROOT / "scripts/publication_check.py")
publication = importlib.util.module_from_spec(spec)
spec.loader.exec_module(publication)


class LicensePackagingTests(unittest.TestCase):
    def test_staged_python_tree_keeps_licenses_but_drops_local_build_origins(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            files = {"pkg/__pycache__/module.cpython.pyc": b"compiled build path",
                     "pkg/module.py": b"# synthetic source\n",
                     "pkg-1.dist-info/direct_url.json": b'{"url":"file:///private-build/source"}',
                     "pkg-1.dist-info/METADATA": b"License-Expression: MIT\n",
                     "pkg-1.dist-info/licenses/LICENSE": b"Synthetic copyright notice"}
            for name, contents in files.items():
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(contents)
            subprocess.run([sys.executable, ROOT / "packaging/clean_python.py", root], check=True)
            self.assertFalse((root / "pkg/__pycache__").exists())
            self.assertFalse((root / "pkg-1.dist-info/direct_url.json").exists())
            for name in ("pkg/module.py", "pkg-1.dist-info/METADATA", "pkg-1.dist-info/licenses/LICENSE"):
                self.assertEqual((root / name).read_bytes(), files[name])
            # Repeated staging cleanup must be harmless.
            subprocess.run([sys.executable, ROOT / "packaging/clean_python.py", root], check=True)
            subprocess.run([sys.executable, "-m", "compileall", "-q", "-s", root, "-p", "/", root], check=True)
            bytecode = next((root / "pkg/__pycache__").glob("*.pyc"))
            code = marshal.loads(bytecode.read_bytes()[16:])
            self.assertEqual(code.co_filename, "/pkg/module.py")

    def test_sidecar_declares_and_ships_the_project_license(self):
        project = tomllib.loads((ROOT / "sync/pyproject.toml").read_text())["project"]
        self.assertEqual(project.get("license"), "MIT")
        self.assertIn("LICENSE", project.get("license-files", []))
        self.assertEqual((ROOT / "sync/LICENSE").read_bytes(), (ROOT / "LICENSE").read_bytes())

    def test_binary_install_requires_qt_license_notices(self):
        required = ("LGPL-3.0-only.txt", "GPL-3.0-only.txt")
        install = (ROOT / "CMakeLists.txt").read_text()
        smoke = (ROOT / "scripts/qa_smoke.py").read_text()
        for name in required:
            self.assertTrue((ROOT / "LICENSES" / name).is_file())
            self.assertIn("LICENSES/" + name, install)
            self.assertIn("share/licenses/chitra/" + name, smoke)

    def test_bundled_map_license_and_standalone_sidecar_source_are_preserved(self):
        package = (ROOT / "packaging/PKGBUILD.in").read_text()
        self.assertIn("'CC-BY-4.0'", package)
        for source in (".github/workflows/release.yml", "packaging/PKGBUILD.in"):
            self.assertIn("sync/LICENSE", (ROOT / source).read_text())

    def test_only_a_pushed_tag_can_publish_a_release(self):
        workflow = (ROOT / ".github/workflows/release.yml").read_text()
        build, publish = workflow.split("\n  publish:\n")
        self.assertNotIn(": write", build)
        self.assertNotIn("gh release", build)
        self.assertIn("\n    if: github.event_name == 'push' && github.ref_type == 'tag'\n", publish)
        # The artifact upload and dist/* both skip dotfiles, so one would be checksummed but never published.
        self.assertNotIn("dist/.", workflow)


class PublicationFilesTests(unittest.TestCase):
    def test_forced_tracked_data_is_rejected_without_echoing_its_contents(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "-q", root], check=True)
            data = {".env": "PRIVATE_VALUE", "copied.dat": "SQLite format 3\0payload",
                    "cookies.txt": "# Netscape HTTP Cookie File\nPRIVATE_VALUE",
                    "lwp.txt": "#LWP-Cookies-2.0\nSet-Cookie3: X-APPLE=PRIVATE_VALUE",
                    "token.cookiejar": "PRIVATE_VALUE",
                    "response.json": json.dumps({"nested": [{"session_token": "PRIVATE_VALUE"}]}),
                    "notes.md": "/" + "home" + "/synthetic-user/work/file"}
            for name, contents in data.items():
                (root / name).write_text(contents)
            subprocess.run(["git", "add", "--", *data], cwd=root, check=True)
            failures = publication.check_files(root)
            self.assertEqual(len(failures), len(data), failures)
            self.assertNotIn("PRIVATE_VALUE", "\n".join(failures))
            for name in data:
                self.assertTrue(any(f.startswith(name + ":") for f in failures))
            # Recovery: removing staged data clears the failure.
            subprocess.run(["git", "rm", "--cached", "-q", "--", *data], cwd=root, check=True)
            self.assertEqual(publication.check_files(root), [])

    def test_examples_translations_and_internal_symlinks_are_allowed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "-q", root], check=True)
            (root / ".env.example").write_text("CACHE_LIMIT=20\n")
            (root / "en.json").write_text(json.dumps({"Sign in": "Sign in"}))
            (root / "LICENSE").write_text("Synthetic notice")
            (root / "notice").symlink_to("LICENSE")
            (root / "outside").symlink_to(root.parent / "private")
            subprocess.run(["git", "add", "."], cwd=root, check=True)
            self.assertEqual(publication.check_files(root),
                             ["outside: symlink points outside the source tree"])

    def test_local_account_data_and_build_output_are_ignored(self):
        paths = [".env", "sync/.env.local", "icloud-session/cookies", "catalog.db",
                 "catalog.db-wal", "catalog.db-shm", ".worktrees/sample/README.md",
                 "build-debug/CMakeCache.txt", "dist/sample.whl",
                 "user.cookiejar", "apple-id", "settings.ini"]
        # Use a standalone repo: this clone's private .git/info/exclude must not help.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "-q", root], check=True)
            (root / ".gitignore").write_bytes((ROOT / ".gitignore").read_bytes())
            result = subprocess.run(["git", "check-ignore", "--no-index", *paths], cwd=root,
                                    capture_output=True, text=True)
            self.assertEqual(set(result.stdout.splitlines()), set(paths))
            allowed = [".env.example", "sync/.env.example", "share/migrations/001_example.sql",
                       "tests/example.json", "docs/screenshot.png", "sync/uv.lock"]
            result = subprocess.run(["git", "check-ignore", "--no-index", *allowed], cwd=root,
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 1, result.stdout)

    def test_cc0_fixture_check_rejects_unstripped_exif_non_cc0_and_undeclared_files(self):
        import hashlib
        clean_jpg = b"\xff\xd8\xff\xe0\x00\x04\x00\x00\xff\xd9"
        exif_jpg = b"\xff\xd8\xff\xe1\x00\x08Exif\x00\x00\xff\xd9"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "-q", root], check=True)
            cc0 = root / "fixtures/cc0"
            cc0.mkdir(parents=True)
            (cc0 / "good.jpg").write_bytes(clean_jpg)
            (cc0 / "dirty.jpg").write_bytes(exif_jpg)
            (cc0 / "stray.jpg").write_bytes(clean_jpg)
            manifest = {
                "assets": [
                    {"id": "good", "file": "good.jpg", "sha256": hashlib.sha256(clean_jpg).hexdigest(),
                     "license": "CC0-1.0", "source_url": "https://commons.wikimedia.org/wiki/File:Good.jpg"},
                    {"id": "dirty", "file": "dirty.jpg", "sha256": "",
                     "license": "CC-BY-4.0", "source_url": "https://commons.wikimedia.org/wiki/File:Dirty.jpg"},
                ]
            }
            (cc0 / "manifest.json").write_text(json.dumps(manifest))
            subprocess.run(["git", "add", "."], cwd=root, check=True)
            failures = publication.check_files(root)
            joined = "\n".join(failures)
            self.assertIn("non-CC0 license", joined)
            self.assertIn("missing or invalid sha256", joined)
            self.assertIn("unstripped JPEG metadata", joined)
            self.assertIn("untracked by fixtures/cc0/manifest.json", joined)

            # Recovery: strip metadata, fix license, and remove undeclared file.
            (cc0 / "dirty.jpg").write_bytes(clean_jpg)
            (cc0 / "stray.jpg").unlink()
            manifest["assets"][1]["sha256"] = hashlib.sha256(clean_jpg).hexdigest()
            manifest["assets"][1]["license"] = "CC0-1.0"
            (cc0 / "manifest.json").write_text(json.dumps(manifest))
            subprocess.run(["git", "add", "-A"], cwd=root, check=True)
            self.assertEqual(publication.check_files(root), [])


class DependencyAuditTests(unittest.TestCase):
    def test_advisories_are_reported_and_a_fixed_version_recovers(self):
        query = unittest.mock.Mock(return_value={"results": [{"vulns": [{"id": "GHSA-synthetic"}]}]})
        with tempfile.TemporaryDirectory() as tmp:
            lock = Path(tmp) / "uv.lock"
            lock.write_text('[[package]]\nname="example"\nversion="1.0"\nsource={registry="https://pypi.org/simple"}\n')
            count, failures = publication.check_dependencies(lock, query)
            self.assertEqual(count, 1)
            self.assertEqual(failures, ["example 1.0: GHSA-synthetic"])
            self.assertEqual(query.call_args.args[0],
                             [{"package": {"name": "example", "ecosystem": "PyPI"}, "version": "1.0"}])
            query.return_value = {"results": [{}]}
            self.assertEqual(publication.check_dependencies(lock, query), (1, []))

    def test_incomplete_or_failed_audit_cannot_report_success(self):
        lock = ROOT / "sync/uv.lock"
        for response in ({"results": []}, {"results": None}, {}, {"results": [None]}):
            with self.subTest(response=response), self.assertRaises((ValueError, KeyError)):
                publication.check_dependencies(lock, lambda queries: response)
        with patch.object(publication, "check_dependencies", side_effect=OSError("offline")), \
                patch("sys.argv", ["publication_check", "dependencies"]):
            self.assertEqual(publication.main(), 2)


if __name__ == "__main__":
    unittest.main()
