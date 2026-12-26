"""Offline unit tests for chitra-sync probe and log redaction."""

from __future__ import annotations

import datetime as dt
import importlib
import importlib.metadata
import io
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from pyicloud.exceptions import PyiCloudAPIResponseException, PyiCloudPCSTimeoutException

import chitra_sync
from chitra_sync import cli
from chitra_sync.probe import run_probe
from chitra_sync.redact import RedactingTextIO, redact_email, redact_text


class _FakeResponse:
    def __init__(self, data: bytes) -> None:
        self.content = data


class _FakeAsset:
    def __init__(self, asset_id: str, filename: str, item_type: str = "image", live: bool = False) -> None:
        self.id = asset_id
        self.filename = filename
        self.item_type = item_type
        self.is_live_photo = live
        self.created = dt.datetime(2026, 12, 8, 19, 30, tzinfo=dt.timezone.utc)
        self.dimensions = (4032, 3024)
        self.versions = {
            "thumb": {"url": "https://cvws.icloud-content.com/thumb?token=secret"},
            "medium": {"url": "https://cvws.icloud-content.com/med?token=secret"},
            "original": {"url": "https://cvws.icloud-content.com/orig?token=secret"},
        }

    def download(self, version: str = "original") -> _FakeResponse:
        assert version == "thumb"
        return _FakeResponse(b"\xff\xd8\xff\xe0FAKEJPEG")


class _FakeAlbum:
    def __init__(self, assets: list[_FakeAsset], total: int | None = None) -> None:
        self._assets = assets
        self._total = len(assets) if total is None else total

    def __len__(self) -> int:
        return self._total

    @property
    def photos(self):
        yield from self._assets


class _FakeLibrary:
    def __init__(self, zone_name: str, assets: list[_FakeAsset], total: int, fav_count: int) -> None:
        self.zone_name = zone_name
        self.indexing_state = "FINISHED"
        self.current_sync_token = "tok-123"
        self.all = _FakeAlbum(assets, total=total)
        self.albums = {"All Photos": self.all, "Favorites": _FakeAlbum(assets[:1], total=fav_count)}


class _FakePhotosService:
    def __init__(self, libraries: dict[str, _FakeLibrary]) -> None:
        self.libraries = libraries


class _FakeSession:
    def __init__(self, token: str | None = None) -> None:
        self.data = {"session_token": token} if token else {}


class _FakeService:
    def __init__(
        self,
        apple_id: str,
        *,
        cached_token: str | None = None,
        reuse_ok: bool = False,
        require_2fa: bool = False,
        valid_code: str = "123456",
        libraries: dict[str, _FakeLibrary] | None = None,
    ) -> None:
        self.apple_id = apple_id
        self.session = _FakeSession(cached_token)
        self.data: dict = {}
        self._reuse_ok = reuse_ok
        self.requires_2fa = require_2fa
        self.requires_2sa = False
        self.is_trusted_session = not require_2fa
        self._valid_code = valid_code
        self.trusted_called = False
        self.photos = _FakePhotosService(
            libraries
            or {
                "root": _FakeLibrary("PrimarySync", [_FakeAsset("id1", "IMG_0001.HEIC", live=True)], 54321, 890),
                "shared": _FakeLibrary("SharedSync-ABC", [_FakeAsset("id2", "IMG_0002.HEIC")], 412, 12),
            }
        )

    def _validate_token(self) -> dict:
        if not self._reuse_ok:
            raise PyiCloudAPIResponseException("Invalid token", 421)
        return self.data

    def _update_state(self) -> None:
        pass

    def validate_2fa_code(self, code: str) -> bool:
        if code == self._valid_code:
            self.requires_2fa = False
            return True
        return False

    def trust_session(self) -> bool:
        self.trusted_called = True
        self.is_trusted_session = True
        return True


class RedactTests(unittest.TestCase):
    def test_redact_email(self) -> None:
        self.assertEqual(redact_email("alice@example.com"), "a***@example.com")
        self.assertEqual(redact_email("a@example.com"), "*@example.com")

    def test_redact_text_strips_query_tokens_and_emails(self) -> None:
        raw = (
            "GET https://cvws.icloud-content.com/x?e=123&sig=abc "
            "https://example.com/api?secret=1 "
            "session_token=SUPERSECRET user=alice@example.com"
        )
        scrubbed = redact_text(raw)
        self.assertNotIn("SUPERSECRET", scrubbed)
        self.assertNotIn("sig=abc", scrubbed)
        self.assertNotIn("secret=1", scrubbed)
        self.assertNotIn("alice@example.com", scrubbed)
        self.assertIn("https://cvws.icloud-content.com/<redacted>", scrubbed)
        self.assertIn("https://example.com/api?<redacted>", scrubbed)
        self.assertIn("a***@example.com", scrubbed)

    def test_redact_text_strips_the_signed_path_on_the_china_host_too(self) -> None:
        scrubbed = redact_text("failed: https://cvws.icloud-content.com.cn/B/SIGNEDPATH/IMG.MOV?e=123&sig=abc x")
        self.assertNotIn("SIGNEDPATH", scrubbed)
        self.assertIn("https://cvws.icloud-content.com.cn/<redacted> x", scrubbed)

    def test_redact_text_scrubs_json_bearer_cookies_and_underscore_keys(self) -> None:
        raw = (
            '{"session_token": "SECRET_SESS", "x_apple_auth": "SECRET_X", "dsid": 987654321}\n'
            "{'access_token': 'ACC_SECRET', 'pcs_token': 'PCS_SECRET', 'session_id': 'SID_SECRET'}\n"
            "Authorization: Bearer eyJhbGciOiJIUzI1NiJ9.payload.sig_secret\n"
            "Cookie: a=1; X-APPLE-WEBAUTH-TOKEN=COOKIE_SECRET; dsid=111222\n"
            "Set-Cookie: X-APPLE-WEBAUTH-USER=SETCOOKIE_SECRET; Path=/; HttpOnly\n"
            "x_apple_webauth_token=UNDERSCORE_SECRET dsid=555666 session_id=SID2 access_token=AT2 pcs_token=PT2\n"
            "SAFE_NEXT_LINE=keep_me"
        )
        scrubbed = redact_text(raw)
        for secret in (
            "SECRET_SESS",
            "SECRET_X",
            "987654321",
            "ACC_SECRET",
            "PCS_SECRET",
            "SID_SECRET",
            "eyJhbGciOiJIUzI1NiJ9",
            "sig_secret",
            "COOKIE_SECRET",
            "111222",
            "SETCOOKIE_SECRET",
            "UNDERSCORE_SECRET",
            "555666",
            "SID2",
            "AT2",
            "PT2",
        ):
            self.assertNotIn(secret, scrubbed)
        self.assertIn("SAFE_NEXT_LINE=keep_me", scrubbed)
        self.assertIn("Authorization: Bearer <redacted>", scrubbed)
        self.assertIn('{"session_token": "<redacted>"', scrubbed)

    def test_redact_text_scrubs_values_containing_opposite_quote(self) -> None:
        raw = (
            '{"password": "abc\'def", "session_token": "tok\'123"}\n'
            "{'password': 'ghi\"jkl', 'x_apple_auth': 'hdr\"456'}\n"
            'password="m\'n" session_token=\'p"q\'\n'
        )
        scrubbed = redact_text(raw)
        for secret in ("abc'def", "tok'123", 'ghi"jkl', 'hdr"456', "m'n", 'p"q'):
            self.assertNotIn(secret, scrubbed)

    def test_probe_result_to_dict_redacts_home_in_session_dir(self) -> None:
        from chitra_sync.probe import ProbeResult

        home = Path.home()
        res = ProbeResult(
            ok=True,
            apple_id="alice@example.com",
            session_dir=str(home / ".local/share/chitra/icloud-session"),
        )
        data = res.to_dict()
        self.assertEqual(data["apple_id"], "a***@example.com")
        self.assertEqual(data["session_dir"], "~/.local/share/chitra/icloud-session")

    def test_redacting_text_io_buffers_lines_and_scrubs_split_writes(self) -> None:
        sink = io.StringIO()
        wrapped = RedactingTextIO(sink)
        wrapped.write("Authorization: Bearer ")
        wrapped.write("eyJ_SPLIT_JWT_SECRET\n")
        wrapped.write('{"session_token": "SPLIT_JSON_SECRET"}')
        wrapped.flush()
        out = sink.getvalue()
        self.assertNotIn("eyJ_SPLIT_JWT_SECRET", out)
        self.assertNotIn("SPLIT_JSON_SECRET", out)
        self.assertIn("Authorization: Bearer <redacted>", out)
        self.assertIn('{"session_token": "<redacted>"}', out)


class ProbeTests(unittest.TestCase):
    def test_fresh_login_with_2fa_and_shared_library(self) -> None:
        saved_ids: list[str] = []

        def factory(apple_id: str, password=None, cookie_directory=None, authenticate=True):
            if not authenticate:
                return _FakeService(apple_id, cached_token=None, reuse_ok=False)
            self.assertEqual(password, "hunter2")
            return _FakeService(apple_id, require_2fa=True, valid_code="654321")

        with tempfile.TemporaryDirectory() as tmp:
            err = io.StringIO()
            res = run_probe(
                apple_id="Alice@Example.com",
                session_dir=Path(tmp) / "sess",
                service_factory=factory,
                input_fn=lambda _: "654321",
                password_fn=lambda _: "hunter2",
                err_stream=err,
                save_apple_id_fn=lambda v: saved_ids.append(v) or True,
                load_apple_id_fn=lambda: None,
            )

        self.assertTrue(res.ok)
        self.assertFalse(res.reused_session)
        self.assertTrue(res.requires_2fa_completed)
        self.assertTrue(res.trusted_session)
        self.assertEqual(saved_ids, ["alice@example.com"])
        self.assertEqual(len(res.libraries), 2)
        self.assertEqual(res.libraries[0].total_photos, 54321)
        self.assertEqual(res.libraries[0].favorites_count, 890)
        self.assertTrue(res.libraries[0].has_sync_token)
        self.assertTrue(res.libraries[0].thumb_download_ok)
        self.assertEqual(res.libraries[1].zone_name, "SharedSync-ABC")

        as_dict = res.to_dict()
        self.assertEqual(as_dict["apple_id"], "a***@example.com")

    def test_reuses_cached_session_without_password_prompt(self) -> None:
        def factory(apple_id: str, password=None, cookie_directory=None, authenticate=True):
            self.assertFalse(authenticate)
            return _FakeService(apple_id, cached_token="tok", reuse_ok=True)

        def fail_password(_: str) -> str:
            raise AssertionError("password_fn should not be called when cached session is valid")

        with tempfile.TemporaryDirectory() as tmp:
            res = run_probe(
                apple_id="alice@example.com",
                session_dir=Path(tmp) / "sess",
                recheck_only=True,
                service_factory=factory,
                password_fn=fail_password,
                err_stream=io.StringIO(),
                save_apple_id_fn=lambda _: True,
                load_apple_id_fn=lambda: None,
            )

        self.assertTrue(res.ok)
        self.assertTrue(res.reused_session)
        self.assertTrue(res.trusted_session)

    def test_recheck_fails_cleanly_when_no_cached_session(self) -> None:
        def factory(apple_id: str, password=None, cookie_directory=None, authenticate=True):
            return _FakeService(apple_id, cached_token=None, reuse_ok=False)

        with tempfile.TemporaryDirectory() as tmp:
            res = run_probe(
                apple_id="alice@example.com",
                session_dir=Path(tmp) / "sess",
                recheck_only=True,
                service_factory=factory,
                err_stream=io.StringIO(),
                load_apple_id_fn=lambda: None,
            )

        self.assertFalse(res.ok)
        self.assertIn("No valid cached", res.error or "")
        self.assertIsNotNone(res.hint)

    def test_adp_pcs_timeout_sets_adp_blocked_and_hint(self) -> None:
        def factory(apple_id: str, password=None, cookie_directory=None, authenticate=True):
            if not authenticate:
                return _FakeService(apple_id, cached_token=None, reuse_ok=False)
            raise PyiCloudPCSTimeoutException("Timed out waiting for PCS consent")

        with tempfile.TemporaryDirectory() as tmp:
            res = run_probe(
                apple_id="alice@example.com",
                session_dir=Path(tmp) / "sess",
                service_factory=factory,
                password_fn=lambda _: "hunter2",
                err_stream=io.StringIO(),
                load_apple_id_fn=lambda: None,
            )

        self.assertFalse(res.ok)
        self.assertTrue(res.adp_blocked)
        self.assertIn("Access iCloud Data on the Web", res.hint or "")

    def test_cli_json_output(self) -> None:
        fake = _FakeService("alice@example.com", cached_token="tok", reuse_ok=True)
        with tempfile.TemporaryDirectory() as tmp, patch("chitra_sync.probe.PyiCloudService", return_value=fake):
            out = io.StringIO()
            with patch("sys.stdout", out):
                code = cli.main(["probe", "--apple-id", "alice@example.com", "--session-dir", tmp, "--recheck", "--json"])
        self.assertEqual(code, 0)
        parsed = json.loads(out.getvalue())
        self.assertTrue(parsed["ok"])
        self.assertEqual(parsed["apple_id"], "a***@example.com")

    def test_surfaces_root_library_error_when_only_shared_streams_present(self) -> None:
        class PhotoStreamLibrary:
            zone_name = "PrimarySync"
            albums = {"Trip": object(), "Family": object()}

        class _PhotosWithSwallowedRoot:
            libraries = {"shared": PhotoStreamLibrary()}

            def _get_root_library(self):
                raise RuntimeError("iCloud Photo Library not finished indexing")

        fake = _FakeService("alice@example.com", cached_token="tok", reuse_ok=True)
        fake.data = {"pcsEnabled": True, "pcsServiceIdentitiesIncluded": False}
        fake.photos = _PhotosWithSwallowedRoot()

        with tempfile.TemporaryDirectory() as tmp:
            res = run_probe(
                apple_id="alice@example.com",
                session_dir=Path(tmp) / "sess",
                recheck_only=True,
                service_factory=lambda *a, **kw: fake,
                err_stream=io.StringIO(),
            )

        self.assertFalse(res.ok)
        self.assertTrue(res.pcs_enabled)
        self.assertFalse(res.pcs_service_identities_included)
        self.assertIn("not finished indexing", res.root_error or "")
        self.assertEqual(res.libraries[0].kind, "shared-streams")
        self.assertEqual(res.libraries[0].total_photos, 2)

    def test_trust_session_exception_is_caught_and_redacted(self) -> None:
        fake = _FakeService("alice@example.com", require_2fa=True, valid_code="654321")

        def boom_trust() -> bool:
            raise RuntimeError('trust failed: {"session_token": "LEAK_TRUST_SECRET"} for alice@example.com')

        fake.trust_session = boom_trust  # type: ignore[method-assign]

        def factory(apple_id: str, password=None, cookie_directory=None, authenticate=True):
            if not authenticate:
                return _FakeService(apple_id, cached_token=None, reuse_ok=False)
            return fake

        with tempfile.TemporaryDirectory() as tmp:
            res = run_probe(
                apple_id="alice@example.com",
                session_dir=Path(tmp) / "sess",
                service_factory=factory,
                input_fn=lambda _: "654321",
                password_fn=lambda _: "hunter2",
                err_stream=io.StringIO(),
                load_apple_id_fn=lambda: None,
            )

        self.assertFalse(res.ok)
        self.assertNotIn("LEAK_TRUST_SECRET", res.error or "")
        self.assertNotIn("alice@example.com", res.error or "")
        self.assertIn("trusting this session failed", res.error or "")

    def test_2sa_exception_is_caught_and_redacted(self) -> None:
        fake = _FakeService("alice@example.com", require_2fa=False)
        fake.requires_2sa = True
        fake.trusted_devices = [{"deviceName": "Phone"}]

        def boom_send(_dev) -> bool:
            raise RuntimeError("2sa failed Authorization: Bearer JWT_2SA_SECRET")

        fake.send_verification_code = boom_send  # type: ignore[attr-defined]

        def factory(apple_id: str, password=None, cookie_directory=None, authenticate=True):
            if not authenticate:
                return _FakeService(apple_id, cached_token=None, reuse_ok=False)
            return fake

        with tempfile.TemporaryDirectory() as tmp:
            res = run_probe(
                apple_id="alice@example.com",
                session_dir=Path(tmp) / "sess",
                service_factory=factory,
                input_fn=lambda _: "111111",
                password_fn=lambda _: "hunter2",
                err_stream=io.StringIO(),
                load_apple_id_fn=lambda: None,
            )

        self.assertFalse(res.ok)
        self.assertNotIn("JWT_2SA_SECRET", res.error or "")
        self.assertIn("2SA verification failed", res.error or "")

    def test_server_redacts_what_it_prints_to_its_clients(self) -> None:
        """Third-party prints to stdout and stderr reach the clients' log only redacted."""
        captured_out = io.StringIO()
        logged: list[str] = []

        class _Hub:
            def __init__(self, folder, paths) -> None:
                pass

            def write(self, text: str) -> int:
                logged.append(text)
                return len(text)

            def flush(self) -> None:
                pass

            def run(self, server) -> None:
                server.run_forever()

            wake = say_goodbye = close = lambda *args: None

        class _ChattyServer:
            def __init__(self, **kwargs) -> None:
                pass

            def run_forever(self) -> int:
                print('{"session_token": "LEAKED_STDOUT_TOKEN"}')
                print("Set-Cookie: X-APPLE-WEBAUTH-TOKEN=LEAKED_STDERR_COOKIE; Path=/", file=cli.sys.stderr)
                return 0

        with tempfile.TemporaryDirectory() as tmp, open(f"{tmp}/lock", "w") as lock:
            with (
                patch("sys.stdout", captured_out),
                patch("sys.stderr", io.StringIO()),
                patch("chitra_sync.hub.Hub", _Hub),
                patch("chitra_sync.server.SyncServer", _ChattyServer),
                patch("os.dup2"),  # it would point this process's own output at /dev/null
                patch("os._exit", side_effect=lambda code: cli.sys.exit(code)),
                self.assertRaises(SystemExit) as ended,
            ):
                cli.main(["server", "--db", f"{tmp}/c.db", "--cache-dir", f"{tmp}/cache",
                          "--session-dir", f"{tmp}/sess", "--lock-fd", str(lock.fileno())])

        self.assertEqual(ended.exception.code, 0)
        self.assertEqual(captured_out.getvalue(), "ready\n")  # all that its starter gets
        log = "".join(logged)
        self.assertNotIn("LEAKED_STDOUT_TOKEN", log)
        self.assertNotIn("LEAKED_STDERR_COOKIE", log)
        self.assertEqual(log.count("<redacted>"), 2, log)


class VersionTests(unittest.TestCase):
    def test_without_package_metadata_the_version_is_not_a_stale_number(self):
        """A hard-coded fallback kept saying 0.1.0 through two later releases (#414)."""
        self.addCleanup(importlib.reload, chitra_sync)
        with patch("importlib.metadata.version", side_effect=importlib.metadata.PackageNotFoundError):
            self.assertEqual(importlib.reload(chitra_sync).__version__, "unknown")

    def test_the_version_goes_to_stdout(self):
        """The release workflow reads it there."""
        out, err = io.StringIO(), io.StringIO()
        with patch("sys.stdout", out), patch("sys.stderr", err), self.assertRaises(SystemExit) as ended:
            cli.main(["--version"])
        self.assertEqual(ended.exception.code, 0)
        self.assertEqual((out.getvalue(), err.getvalue()), (f"chitra-sync {chitra_sync.__version__}\n", ""))


if __name__ == "__main__":
    unittest.main()
