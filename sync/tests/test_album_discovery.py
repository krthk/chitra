"""Album discovery races and recovery across durable checkpoints (offline only)."""
from __future__ import annotations

import contextlib
import datetime as dt
import io
import sqlite3
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

from chitra_sync import reading as reading_mod
from chitra_sync import writing as writing_mod
from chitra_sync.db import AlbumRow
from chitra_sync.server import SyncServer
from test_server import _FakeAlbum, _FakeAsset, _FakeLibrary, _FakeService


class AlbumDiscoveryTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        now = dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)
        self.photo = _FakeAsset("photo", "PHOTO.JPG", now)
        self.primary = _FakeLibrary("PrimarySync", [self.photo])
        self.primary.albums = {"old": SimpleNamespace(id="old", name="Old", photos=[self.photo])}
        self.api = _FakeService({"primary": self.primary})
        self.out = io.StringIO()
        self.srv = self.new_server()
        p = patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0)
        p.start()
        self.addCleanup(p.stop)

    def new_server(self):
        srv = SyncServer(db_path=self.root / "catalog.db", cache_dir=self.root / "cache",
                         session_dir=self.root / "session", out_stream=self.out, err_stream=io.StringIO(),
                         service_factory=lambda *a, **kw: self.api,
                         load_apple_id_fn=lambda: "fixture@example.com", save_apple_id_fn=lambda _: True)
        self.addCleanup(srv.shutdown)
        srv._do_auth_resume("fixture@example.com")
        return srv

    def rows(self, query):
        with contextlib.closing(sqlite3.connect(self.root / "catalog.db")) as conn:
            return conn.execute(query).fetchall()

    def test_relation_cursor_rewinds_atomically_only_for_new_or_restored_user_albums(self):
        old = AlbumRow(source_id="icloud", album_id="old", zone_name="PrimarySync", kind="album", title="Old")
        new = AlbumRow(source_id="icloud", album_id="new", zone_name="PrimarySync", kind="album", title="New")
        db = self.srv.db
        db.sync_albums_metadata("icloud", [old])

        def checkpoint():
            db.upsert_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY, sync_token="known",
                                 total_remote_count=1, initial_crawl_done=True)

        checkpoint()
        old.title = "Renamed"
        db.sync_albums_metadata("icloud", [old])
        self.assertEqual(db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY).sync_token, "known")
        with contextlib.closing(sqlite3.connect(self.root / "catalog.db")) as conn:
            conn.execute("CREATE TRIGGER reject_new BEFORE INSERT ON albums WHEN NEW.album_id='new' "
                         "BEGIN SELECT RAISE(ABORT, 'synthetic failure'); END")
            with self.assertRaises(sqlite3.IntegrityError):
                db.sync_albums_metadata("icloud", [old, new])
            # The rewind rolls back with the failed metadata transaction.
            self.assertEqual(db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY).sync_token, "known")
            self.assertEqual(self.rows("SELECT album_id FROM albums"), [("old",)])
            conn.execute("DROP TRIGGER reject_new")
        db.sync_albums_metadata("icloud", [old, new])
        self.assertIsNone(db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY))
        checkpoint()
        db.sync_albums_metadata("icloud", [old], gone=["new"])
        self.assertEqual(db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY).sync_token, "known")
        db.sync_albums_metadata("icloud", [old, new])
        self.assertIsNone(db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY))
        # An album known to have no relation behind the position (#823) only leaves the read owed,
        # and that too rolls back with a failed transaction.
        db.save_album_relations_position("known", 1, done=True, seen={"old", "new"})
        later = AlbumRow(source_id="icloud", album_id="later", zone_name="PrimarySync", kind="album", title="Later")
        with contextlib.closing(sqlite3.connect(self.root / "catalog.db")) as conn:
            conn.execute("CREATE TRIGGER reject_later BEFORE INSERT ON albums WHEN NEW.album_id='later' "
                         "BEGIN SELECT RAISE(ABORT, 'synthetic failure'); END")
            with self.assertRaises(sqlite3.IntegrityError):
                db.sync_albums_metadata("icloud", [old, new, later])
            self.assertTrue(db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY).initial_crawl_done)
            conn.execute("DROP TRIGGER reject_later")
        db.sync_albums_metadata("icloud", [old, new, later])
        state = db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY)
        self.assertEqual((state.sync_token, state.initial_crawl_done), ("known", False))
        # One the catalog had before starts over whatever is known.
        db.sync_albums_metadata("icloud", [old, new], gone=["later"])
        db.sync_albums_metadata("icloud", [old, new, later])
        self.assertIsNone(db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY))

    def test_early_listing_is_refreshed_when_zone_delta_changes_albums(self):
        # A library still to be read, such as one just joined: the albums are listed before any photo.
        self.api.photos.libraries["shared"] = _FakeLibrary("SharedSync-A", [])
        self.srv.db.upsert_zone_state("PrimarySync", sync_token="before", total_remote_count=1,
                                      initial_crawl_done=True)
        self.srv.db.upsert_zone_state(reading_mod.USER_ALBUMS_SYNC_SENTINEL, sync_token=None,
                                      total_remote_count=0, initial_crawl_done=False)
        original = self.primary._client.iter_changes
        discover = self.srv._discover_user_albums
        calls = []

        def changes(*, zone_req):
            if zone_req.desiredRecordTypes is not None:  # the people or faces
                yield from original(zone_req=zone_req)
                return
            calls.append("photo-delta")
            self.primary.albums["old"].name = "Renamed"
            self.primary.albums["new"] = SimpleNamespace(id="new", name="New", photos=[self.photo])
            self.primary._changes = [{"recordName": aid, "recordType": "CPLAlbum"} for aid in ("old", "new")]
            yield from original(zone_req=zone_req)

        def listing(*args, **kwargs):
            calls.append("album-listing")
            return discover(*args, **kwargs)

        with patch.object(self.primary._client, "iter_changes", changes), \
                patch.object(self.srv, "_discover_user_albums", listing):
            self.srv._run_sync("incremental")
        # The early listing is from before the delta changed the albums: it is listed again.
        self.assertEqual(calls, ["album-listing", "photo-delta", "album-listing"])
        # No more remote album records: an advanced zone token must not hide the change.
        self.primary._changes = []
        self.srv._run_sync("incremental")
        self.assertEqual(self.rows("SELECT album_id, title FROM albums WHERE is_deleted=0 ORDER BY album_id"),
                         [("new", "New"), ("old", "Renamed")])
        self.assertEqual(self.rows("SELECT album_id, asset_id FROM album_assets ORDER BY album_id"),
                         [("new", "photo"), ("old", "photo")])

    def test_ordinary_refresh_applies_photo_delta_before_shared_listing(self):
        calls = []

        class PhotoStreamLibrary:
            def refresh_albums(self):
                calls.append("shared-list")
                return []

        self.api.photos._shared_library = PhotoStreamLibrary()
        self.srv._run_sync("incremental")
        calls.clear()
        original = self.primary._client.iter_changes

        def changes(*, zone_req):
            if zone_req.desiredRecordTypes is None:  # not the people or faces
                calls.append("photo-delta")
            yield from original(zone_req=zone_req)

        with patch.object(self.primary._client, "iter_changes", changes):
            self.srv._run_sync("incremental")
        self.assertEqual(calls, ["photo-delta", "shared-list"])

    def test_reappearing_shared_album_retries_same_tag_after_restart(self):
        album = _FakeAlbum([self.photo])
        album.id, album.name, album._album_ctag, album.sharing_type = "stream", "Friends", "same-tag", "owned"

        class PhotoStreamLibrary:
            albums = [album]

            def refresh_albums(self):
                return self.albums

        stream = PhotoStreamLibrary()
        self.api.photos._shared_library = stream
        self.srv._run_sync("incremental")
        stream.albums = []
        self.srv._run_sync("incremental")
        self.assertEqual(self.rows("SELECT asset_id FROM album_assets WHERE source_id='icloud_shared'"), [])
        stream.albums = [album]
        original = self.srv._emit

        def interrupt_after_publication(event, *clients):
            original(event, *clients)
            if event.get("event") == "albums_updated":
                self.srv._sync_cancel.set()

        with patch.object(self.srv, "_emit", interrupt_after_publication):
            self.srv._run_sync("incremental")
        self.assertEqual(self.srv.db.get_album_sync_tags("icloud_shared"), {"stream": ""})
        self.srv.shutdown()
        self.srv = self.new_server()
        self.srv._run_sync("incremental")
        self.assertEqual(self.rows("SELECT asset_id FROM album_assets WHERE source_id='icloud_shared'"), [("photo",)])
        self.assertEqual(self.srv.db.get_album_sync_tags("icloud_shared"), {"stream": "same-tag"})

    def test_album_created_during_crawl_replays_shared_relations_after_restart(self):
        shared_photo = _FakeAsset("shared-photo", "SHARED.JPG", self.photo.created)
        shared = _FakeLibrary("SharedSync-fixture", [shared_photo])
        shared.scope = "shared-library"
        self.api.photos.libraries["shared"] = shared
        requests = []

        class RelationSession:
            def post(self, url, *, json, **kwargs):
                requests.append(json["zones"][0].get("syncToken"))
                records = [] if requests[-1] == "relations-done" else [{
                    "recordName": "shared-photo-IN-late", "recordType": "CPLContainerRelation",
                    "fields": {"containerId": {"value": "late"}, "itemId": {"value": "shared-photo"}},
                }]
                return SimpleNamespace(json=lambda: {"zones": [{
                    "syncToken": "relations-done", "moreComing": False, "records": records,
                }]})

        self.primary.service = SimpleNamespace(session=RelationSession(), service_endpoint="https://ck.example.invalid",
                                               params={})
        original_page = self.primary.all._get_photos_at

        def page(offset, direction, page_size):
            # Per-album PrimarySync index cannot enumerate this SharedSync photo.
            self.primary.albums["late"] = SimpleNamespace(id="late", name="Late", photos=[])
            return original_page(offset, direction, page_size)

        with patch.object(self.primary.all, "_get_photos_at", page):
            self.srv._run_sync("incremental")
        self.assertEqual(requests, [None])
        self.primary._changes = [{"recordName": "late", "recordType": "CPLAlbum"}]
        original_emit = self.srv._emit

        def interrupt_after_rediscovery(event, *clients):
            original_emit(event, *clients)
            if event.get("event") == "albums_updated":
                self.srv._sync_cancel.set()

        with patch.object(self.srv, "_emit", interrupt_after_rediscovery):
            self.srv._run_sync("incremental")
        # Publishing the new album and invalidating the old cursor must be atomic.
        self.assertIsNone(self.srv.db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY))
        self.srv.shutdown()
        self.srv = self.new_server()
        self.primary._changes = []
        self.srv._run_sync("incremental")
        self.assertEqual(self.rows("SELECT asset_id FROM album_assets WHERE album_id='late'"), [("shared-photo",)])
        self.assertEqual(requests, [None, None])
        checkpoint = self.srv.db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY)
        self.assertTrue(checkpoint.initial_crawl_done)
        # Renames and unchanged listings retain the incremental cursor.
        self.primary.albums["late"].name = "Renamed"
        self.primary._changes = [{"recordName": "late", "recordType": "CPLAlbum"}]
        self.srv._run_sync("incremental")
        self.assertEqual(requests[-1], "relations-done")
        self.assertEqual(requests.count(None), 2)
        self.assertEqual(self.srv.db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY).sync_token,
                         checkpoint.sync_token)
        self.assertEqual(self.rows("SELECT title FROM albums WHERE album_id='late'"), [("Renamed",)])

    def test_focus_sync_skips_shared_albums_during_cooldown_while_manual_and_writes_refresh(self):
        now = dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)
        shared_photo = _FakeAsset("shared-p1", "SHARED.JPG", now)
        listing_calls = []
        fail_listing = [False]

        class FakeSharedAlbum:
            id = "sa-1"
            name = "Family"
            _album_ctag = "tag-1"
            sharing_type = "owned"
            creation_date = now

            def _get_len(self):
                return 1

            def _get_photos_at(self, offset, direction, page_size):
                return [shared_photo] if offset == 0 else []

        class PhotoStreamLibrary:
            def refresh_albums(self):
                listing_calls.append("list")
                if fail_listing[0]:
                    raise RuntimeError("shared streams timeout")
                return [FakeSharedAlbum()]

        self.api.photos._shared_library = PhotoStreamLibrary()
        # A focus reuses the libraries that the discovery setUp started may have found without this one.
        self.srv._ensure_libraries(force_refresh=True)
        clock = [1000.0]

        with patch.object(reading_mod, "_boottime_sec", side_effect=lambda: clock[0]):
            # First run: initial Shared Albums sync always lists them.
            self.srv._sync_trigger = "focus"
            self.srv._run_sync("incremental")
            self.assertEqual(len(listing_calls), 1)
            self.assertEqual(self.rows("SELECT asset_id FROM album_assets WHERE source_id='icloud_shared'"),
                             [("shared-p1",)])

            # Focus sync within cooldown skips Shared Albums listing while still reading photo zones.
            clock[0] += 60.0
            new_photo = _FakeAsset("photo-during-cooldown", "NEW.JPG", now + dt.timedelta(minutes=1))
            self.primary.all._client.add_asset(new_photo)
            self.primary._changes = [{"recordName": new_photo.id, "recordType": "CPLAsset"}]
            self.srv._sync_trigger = "focus"
            self.srv._run_sync("incremental")
            self.assertEqual(len(listing_calls), 1)
            self.assertIn(("photo-during-cooldown",),
                          self.rows("SELECT asset_id FROM assets WHERE source_id='icloud'"))
            self.primary._changes = []

            # Manual refresh (R) via sync_start clears cooldown and lists Shared Albums immediately.
            self.srv.handle_command({"cmd": "sync_start", "mode": "incremental"})
            self.srv._sync_thread.join(timeout=5.0)
            self.assertEqual(len(listing_calls), 2)

            # Focus sync again within cooldown skips.
            clock[0] += 120.0
            self.srv.handle_command({"cmd": "sync_start", "mode": "incremental", "trigger": "focus"})
            self.srv._sync_thread.join(timeout=5.0)
            self.assertEqual(len(listing_calls), 2)

            # Invalidating a Shared Album tag (after a post or removal) forces focus sync to list again.
            self.srv.db.read_shared_album_again("sa-1")
            self.srv._sync_trigger = "focus"
            self.srv._run_sync("incremental")
            self.assertEqual(len(listing_calls), 3)

            # After cooldown expires, focus sync lists Shared Albums again.
            clock[0] += reading_mod.SHARED_ALBUMS_FOCUS_COOLDOWN_SEC + 1.0
            fail_listing[0] = True
            self.srv._sync_trigger = "focus"
            self.srv._run_sync("incremental")
            self.assertEqual(len(listing_calls), 4)

            # A failed listing does not start a fresh cooldown: the next focus retries immediately.
            fail_listing[0] = False
            clock[0] += 10.0
            self.srv._sync_trigger = "focus"
            self.srv._run_sync("incremental")
            self.assertEqual(len(listing_calls), 5)

            # Full sync ignores cooldown even when triggered by focus.
            clock[0] += 10.0
            self.srv._sync_trigger = "focus"
            self.srv._run_sync("full")
            self.assertEqual(len(listing_calls), 6)

            # A failed listing forced while an earlier cooldown is still active invalidates
            # freshness so the next incremental focus sync retries immediately.
            fail_listing[0] = True
            clock[0] += 10.0
            self.srv._sync_trigger = "focus"
            self.srv._run_sync("full")
            self.assertEqual(len(listing_calls), 7)
            fail_listing[0] = False
            clock[0] += 10.0
            self.srv._sync_trigger = "focus"
            self.srv._run_sync("incremental")
            self.assertEqual(len(listing_calls), 8)

            # A successful Shared Album post removal clears cooldown even though the album's
            # sync_tag is preserved, so the next focus sync reconciles the remote album.
            class RemovableAlbum(FakeSharedAlbum):
                service = SimpleNamespace()
                _album_location = "https://ss.invalid/"
                _library = SimpleNamespace(shared_streams_url="https://ss.invalid/webgetalbumslist")

            self.srv._icloud_writes = True
            self.srv._shared_stream_lib = self.api.photos._shared_library
            with patch.object(self.srv, "_list_shared_albums", return_value=[RemovableAlbum()]), \
                 patch.object(writing_mod, "delete_assets", return_value={"shared-p1": True}):
                self.srv._write_shared_album_remove(
                    {"event": "shared_album_removed", "id": 2, "album_id": "sa-1"}, ["shared-p1"])
            self.assertEqual(self.srv.db.get_album_sync_tags("icloud_shared").get("sa-1"), "tag-1")
            clock[0] += 10.0
            self.srv._sync_trigger = "focus"
            self.srv._run_sync("incremental")
            self.assertEqual(len(listing_calls), 9)

            # A post attempt that finds the album closed (closed=True, posted=False) also clears
            # cooldown so the next focus sync reconciles the gone album.
            import threading
            with patch.object(self.srv, "_album_to_post_to", return_value=None):
                self.srv._post_run(
                    "sa-1", ["photo"], request_id=3, cancelled=threading.Event(),
                    session=self.srv._current_session())
            clock[0] += 10.0
            self.srv._sync_trigger = "focus"
            self.srv._run_sync("incremental")
            self.assertEqual(len(listing_calls), 10)

            # Invalidating freshness mid-sync (e.g. a concurrent removal) prevents the older
            # listing from restoring freshness once it finishes.
            orig_read = self.srv._read_shared_album

            def invalidate_during_read(*args, **kwargs):
                self.srv._invalidate_shared_albums_freshness()
                return orig_read(*args, **kwargs)

            self.srv.db.read_shared_album_again("sa-1")
            with patch.object(self.srv, "_read_shared_album", side_effect=invalidate_during_read):
                self.srv._sync_trigger = "focus"
                self.srv._run_sync("incremental")
            self.assertEqual(len(listing_calls), 11)
            clock[0] += 10.0
            self.srv._sync_trigger = "focus"
            self.srv._run_sync("incremental")
            self.assertEqual(len(listing_calls), 12)

            # A manual sync_start arriving while a focus sync has already passed photo reads
            # queues a follow-up manual run instead of being dropped.
            with self.srv._state_lock:
                self.srv._sync_running = True
                self.srv._sync_reading = False
                self.srv._sync_trigger = "focus"
                self.srv._sync_next_mode = None
                self.srv._sync_next_trigger = "manual"
            try:
                self.srv.handle_command({"cmd": "sync_start", "mode": "incremental"})
                with self.srv._state_lock:
                    self.assertEqual(self.srv._sync_next_mode, "incremental")
                    self.assertEqual(self.srv._sync_next_trigger, "manual")
            finally:
                with self.srv._state_lock:
                    self.srv._sync_running = False
                    self.srv._sync_next_mode = None
