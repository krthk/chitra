"""Exercise the shipped bootstrap with synthetic downloads and a fake pacman boundary."""
import fcntl
import hashlib
import io
import json
import os
from pathlib import Path
import pty
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import termios
import unittest

ROOT = Path(__file__).resolve().parents[1]
BASH = shutil.which("bash")
PACKAGE = "chitra-0.2.0-1-x86_64.pkg.tar.zst"
ARCHIVE = "chitra-0.2.0-arch-x86_64.tar.gz"
PAYLOAD = b"synthetic package bytes\n"

# The installer itself is unchanged. Only external commands that identify the
# host, access the network, or install packages are replaced at the PATH boundary.
FAKE_TOOL = r'''
import json
import os
from pathlib import Path
import sys

state = Path(os.environ["INSTALL_TEST_STATE"])
config = json.loads((state / "config.json").read_text())
name, args = Path(sys.argv[0]).name, sys.argv[1:]
event = {"command": name, "args": args}
if name == "sudo":
    event["confirmation"] = sys.stdin.readline().strip()
    if args[1] == "-U":
        event["package"] = Path(args[-1]).read_text()
with (state / "calls.jsonl").open("a") as log:
    log.write(json.dumps(event) + "\n")

if name == "uname":
    print(config.get("system", "Linux") if args == ["-s"] else config.get("arch", "x86_64"))
elif name == "id":
    print(config.get("uid", "1000"))
elif name == "pacman":
    if args == ["-Q", "chitra"]:
        sys.exit(0 if config.get("package_installed") else 1)
    assert args == ["-Q", "archlinux-keyring"], args
    sys.exit(config.get("platform_exit", 0))
elif name == "curl":
    url = next(a for a in args if a.startswith("https://"))
    filename = "releases.json" if url.startswith("https://api.github.com/") else url.rsplit("/", 1)[-1]
    if config.get("fail_download") == filename:
        sys.exit(22)
    Path(args[args.index("--output") + 1]).write_bytes((state / filename).read_bytes())
elif name == "omarchy-theme-set-icons":
    assert args == [], args
    sys.exit(config.get("redraw_exit", 0))
elif name == "sudo":
    assert args[:3] == ["pacman", "-U", "--"] or args[:4] == ["pacman", "-S", "--needed", "--"], args
    assert event["confirmation"] == "y", event
    sys.exit(config.get("install_exit", 0))
else:
    raise AssertionError(name)
'''


class InstallerTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="chitra install ' ")
        self.addCleanup(self.temp.cleanup)
        self.state = Path(self.temp.name)
        self.commands = self.state / "bin"
        self.commands.mkdir()
        self.downloads = self.state / "tmp"
        self.downloads.mkdir()
        tool = self.commands / "fake_tool"
        tool.write_text(f"#!{sys.executable}\n" + FAKE_TOOL)
        tool.chmod(0o755)
        for name in ("uname", "id", "pacman", "curl", "sudo", "omarchy-theme-set-icons"):
            (self.commands / name).symlink_to(tool)
        self.config = {}
        (self.state / PACKAGE).write_bytes(PAYLOAD)
        bundled_installer = b'''#!/bin/bash
set -euo pipefail
[[ ${INSTALL_ARCHIVE_EXIT:-0} == 0 ]] || exit 1
mkdir -p "$PREFIX/bin"
printf '%s\\n' 'synthetic installed app' > "$PREFIX/bin/chitra"
'''
        with tarfile.open(self.state / ARCHIVE, "w:gz") as archive:
            entry = tarfile.TarInfo("chitra-0.2.0-arch-x86_64/install.sh")
            entry.mode = 0o755
            entry.size = len(bundled_installer)
            archive.addfile(entry, io.BytesIO(bundled_installer))
        digest = hashlib.sha256(PAYLOAD).hexdigest()
        archive_digest = hashlib.sha256((self.state / ARCHIVE).read_bytes()).hexdigest()
        (self.state / "SHA256SUMS.txt").write_text(
            f"{'0' * 64}  unused-archive.tar.gz\n{digest}  {PACKAGE}\n{archive_digest}  {ARCHIVE}\n")
        self.release = {"tag_name": "v0.2.0", "draft": False, "prerelease": True,
                        "published_at": "2026-01-02T00:00:00Z",
                        "assets": [{"name": PACKAGE}, {"name": ARCHIVE}, {"name": "SHA256SUMS.txt"}]}
        self.releases = [dict(self.release, tag_name="v0.1.0", prerelease=False,
                              published_at="2026-01-01T00:00:00Z"), self.release,
                         dict(self.release, draft=True, published_at="2026-01-03T00:00:00Z")]

    def calls(self, command):
        log = self.state / "calls.jsonl"
        return [event for line in log.read_text().splitlines()
                if (event := json.loads(line))["command"] == command] if log.exists() else []

    def run_installer(self, *args, source=None):
        (self.state / "config.json").write_text(json.dumps(self.config))
        (self.state / "releases.json").write_text(json.dumps(self.releases))
        env = dict(os.environ, INSTALL_TEST_STATE=str(self.state), TMPDIR=str(self.downloads),
                   PREFIX=str(self.state / "prefix"),
                   HOME=str(self.state / "home"),
                   XDG_DATA_HOME=str(self.state / "home/.local/share"),
                   XDG_CACHE_HOME=str(self.state / "home/.cache"),
                   XDG_CONFIG_HOME=str(self.state / "home/.config"),
                   INSTALL_ARCHIVE_EXIT=str(self.config.get("archive_exit", 0)),
                   PATH=f"{self.commands}{os.pathsep}{os.environ['PATH']}")
        master, slave = pty.openpty()

        def controlling_terminal():
            os.setsid()
            fcntl.ioctl(slave, termios.TIOCSCTTY, 0)

        try:
            # Feed Bash through a pipe, as in curl | bash, while retaining a
            # separate controlling terminal for sudo/pacman's confirmation.
            with subprocess.Popen([BASH, "-s", "--", *args], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                  text=True, env=env, pass_fds=(slave,),
                                  preexec_fn=controlling_terminal) as process:
                os.write(master, b"y\n")
                try:
                    output, _ = process.communicate(
                        source if source is not None else (ROOT / "install.sh").read_text(), timeout=15)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.communicate()
                    raise
                result = subprocess.CompletedProcess(process.args, process.returncode, output)
        finally:
            os.close(master)
            os.close(slave)
        self.assertEqual(list(self.downloads.iterdir()), [], result.stdout)
        return result

    def assert_failure(self, text, *args):
        result = self.run_installer(*args)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn(text, result.stdout)
        self.assertNotIn("Installed Chitra.", result.stdout)
        self.assertEqual(self.calls("sudo"), [], result.stdout)
        return result

    def test_newest_published_prerelease_is_verified_and_installed_with_terminal_input(self):
        result = self.run_installer()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("Installed Chitra.", result.stdout)
        installed = self.calls("sudo")
        self.assertEqual(len(installed), 1)
        self.assertEqual(installed[0]["package"], PAYLOAD.decode())
        self.assertEqual(installed[0]["confirmation"], "y")
        downloads = self.calls("curl")
        self.assertEqual(len(downloads), 3)
        self.assertIn(f"https://github.com/krthk/chitra/releases/download/v0.2.0/{PACKAGE}",
                      downloads[1]["args"])

    def test_package_install_redraws_omarchy_icons_after_pacman(self):
        for redraw_exit in (0, 1):
            with self.subTest(redraw_exit=redraw_exit):
                (self.state / "calls.jsonl").unlink(missing_ok=True)
                self.config = {"redraw_exit": redraw_exit}
                result = self.run_installer()
                # A failed redraw leaves the packaged icon, never a failed install.
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertIn("Installed Chitra.", result.stdout)
                order = [json.loads(line)["command"]
                         for line in (self.state / "calls.jsonl").read_text().splitlines()]
                self.assertEqual(order[-2:], ["sudo", "omarchy-theme-set-icons"])

    def test_failed_pacman_or_user_install_never_redraws_omarchy_icons(self):
        self.config = {"install_exit": 1}
        self.run_installer()
        self.assertEqual(self.calls("omarchy-theme-set-icons"), [])
        self.config = {}
        result = self.run_installer("--user")
        self.assertEqual(result.returncode, 0, result.stdout)
        # Omarchy can't theme a per-user install: its own icon file is never replaced.
        self.assertEqual(self.calls("omarchy-theme-set-icons"), [])

    def test_user_archive_is_verified_and_installed_in_disposable_prefix(self):
        previous_app = self.state / "prefix/bin/chitra"
        previous_app.parent.mkdir(parents=True)
        previous_app.write_text("previous app version\n")
        catalog = self.state / "home/.local/share/chitra/catalog.db"
        catalog.parent.mkdir(parents=True)
        catalog.write_bytes(b"synthetic existing catalog sentinel")
        result = self.run_installer("--user")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("Installed Chitra.", result.stdout)
        self.assertEqual((self.state / "prefix/bin/chitra").read_text(), "synthetic installed app\n")
        self.assertEqual(catalog.read_bytes(), b"synthetic existing catalog sentinel")
        installed = self.calls("sudo")
        self.assertEqual(len(installed), 1)
        self.assertEqual(installed[0]["args"][:4], ["pacman", "-S", "--needed", "--"])
        self.assertEqual(installed[0]["confirmation"], "y")
        # The archive path must keep up with the package's runtime dependencies.
        recipe = (ROOT / "packaging/PKGBUILD.in").read_text()
        depends = re.search(r"\ndepends=\((.*?)\)", recipe, re.S).group(1)
        self.assertLessEqual(set(re.findall(r"'([^']+)'", depends)) | {"uv"},
                             set(installed[0]["args"][4:]))
        self.assertIn(f"https://github.com/krthk/chitra/releases/download/v0.2.0/{ARCHIVE}",
                      self.calls("curl")[1]["args"])

    def test_a_per_user_install_is_updated_in_place(self):
        lockfile = self.state / "prefix/lib/chitra/sync/uv.lock"  # what the archive's installer leaves
        lockfile.parent.mkdir(parents=True)
        lockfile.touch()
        app = self.state / "prefix/bin/chitra"
        app.parent.mkdir()
        app.write_text("previous app version\n")
        result = self.run_installer()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(app.read_text(), "synthetic installed app\n")
        self.assertEqual([call["args"][1] for call in self.calls("sudo")], ["-S"])  # no second copy
        # With the package here too, that is the one to update.
        (self.state / "calls.jsonl").unlink()
        app.write_text("previous app version\n")
        self.config = {"package_installed": True}
        result = self.run_installer()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual([call["args"][1] for call in self.calls("sudo")], ["-U"])
        self.assertEqual(app.read_text(), "previous app version\n")

    def test_corrupt_user_archive_never_installs_dependencies_or_app(self):
        (self.state / ARCHIVE).write_bytes(b"corrupt archive")
        self.assert_failure("Checksum verification failed", "--user")
        self.assertFalse((self.state / "prefix").exists())

    def test_failed_user_dependencies_or_bundled_installer_never_claims_success(self):
        for config, message in (({"install_exit": 1}, "Dependency installation did not complete"),
                                ({"archive_exit": 1}, "Per-user installation did not complete")):
            with self.subTest(config=config):
                self.config = config
                result = self.run_installer("--user")
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn(message, result.stdout)
                self.assertNotIn("Installed Chitra.", result.stdout)
                self.assertFalse((self.state / "prefix").exists())
        self.config = {}
        result = self.run_installer("--user")
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_unsupported_host_and_root_fail_before_network_or_install(self):
        for config, message in (({"system": "Darwin"}, "Linux x86_64"),
                                ({"arch": "aarch64"}, "Linux x86_64"),
                                ({"platform_exit": 1}, "Omarchy / Arch Linux"),
                                ({"uid": "0"}, "normal user")):
            with self.subTest(config=config):
                self.config = config
                self.assert_failure(message)
                self.assertEqual(self.calls("curl"), [])

    def test_missing_pacman_fails_before_network(self):
        (self.commands / "pacman").unlink()
        # Hide the real host pacman too, while retaining commands used in preflight.
        for name in ("python3", "sha256sum"):
            (self.commands / name).symlink_to(shutil.which(name))
        original_path = os.environ["PATH"]
        try:
            os.environ["PATH"] = str(self.commands)
            self.assert_failure("Omarchy / Arch Linux")
        finally:
            os.environ["PATH"] = original_path
        self.assertEqual(self.calls("curl"), [])

    def test_no_releases_or_missing_assets_never_install(self):
        self.releases = []
        self.assert_failure("No published release")
        self.releases = [dict(self.release, assets=[])]
        self.assert_failure("download and checksums")

    def test_invalid_release_metadata_never_installs(self):
        for releases in ({"message": "API rate limit exceeded"}, [None],
                         [dict(self.release, tag_name="v0.2.0/../../bad")]):
            with self.subTest(releases=releases):
                self.releases = releases
                self.assert_failure("Could not select a release")

    def test_download_failure_and_retry(self):
        for filename in ("releases.json", PACKAGE, "SHA256SUMS.txt"):
            with self.subTest(filename=filename):
                self.config = {"fail_download": filename}
                self.assert_failure("Could not fetch" if filename == "releases.json" else "Download failed")
        self.config = {}
        result = self.run_installer()
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_bad_checksum_and_retry(self):
        (self.state / PACKAGE).write_bytes(b"corrupt download\n")
        self.assert_failure("Checksum verification failed")
        (self.state / PACKAGE).write_bytes(PAYLOAD)
        result = self.run_installer()
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_missing_or_duplicate_checksum_never_installs(self):
        manifest = self.state / "SHA256SUMS.txt"
        for text in ("", f"{'z' * 64}  {PACKAGE}\n", manifest.read_text() * 2):
            with self.subTest(text=text):
                manifest.write_text(text)
                self.assert_failure("Missing or ambiguous download checksum")

    def test_cancelled_or_failed_pacman_does_not_claim_success(self):
        for code in (1, 130):
            with self.subTest(code=code):
                self.config = {"install_exit": code}
                result = self.run_installer()
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn("pacman did not complete", result.stdout)
                self.assertNotIn("Installed Chitra.", result.stdout)

    def test_help_and_unknown_arguments_do_not_install(self):
        result = self.run_installer("--help")
        self.assertEqual(result.returncode, 0, result.stdout)
        result = self.run_installer("--unknown")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("Unknown argument", result.stdout)
        self.assertEqual(self.calls("curl"), [])
        self.assertEqual(self.calls("sudo"), [])

    def test_truncated_bootstrap_cannot_start_installation(self):
        source = (ROOT / "install.sh").read_text().split('    sudo pacman -U')[0]
        result = self.run_installer(source=source)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertEqual(self.calls("curl"), [])
        self.assertEqual(self.calls("sudo"), [])


if __name__ == "__main__":
    unittest.main()
