"""Offline unit tests for chitra-sync probe and log redaction."""

from __future__ import annotations

import datetime as dt
import io
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from pyicloud.exceptions import PyiCloudPCSTimeoutException

from chitra_sync import cli
from chitra_sync.probe import run_probe
from chitra_sync.redact import redact_email, redact_text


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

    def _try_reuse_cached_session(self, force_refresh: bool, pause_2fa: bool) -> bool:
        return self._reuse_ok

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


if __name__ == "__main__":
    unittest.main()
