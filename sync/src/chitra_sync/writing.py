"""The sidecar's writes to iCloud: favorites, deletions, album edits, and Shared Album posts.

CloudKitWriting is part of SyncServer (server.py): the session, locks, catalog, capabilities
and command dispatch belong to SyncServer, while CloudKitWriting orchestrates each write run
and updates the catalog once iCloud confirms it.
"""

from __future__ import annotations

import collections
import contextlib
import sqlite3
import tempfile
import threading
from pathlib import Path
from typing import TYPE_CHECKING, Any, Callable, Iterator

if TYPE_CHECKING:
    from .sessionguard import SessionGuard

Session = tuple[Any, "SessionGuard | None"]

from .db import PARTIAL_PREFIX
from .reading import _is_refusal
from .records import _files_to_post, _normalize_item_type
from . import recording
from .shared_album_writes import (
    DELETE_BATCH, IN_PROGRESS, PostNotSent, SharedAlbumRefused, delete_assets, may_post, new_guid, post_file,
    wait_for_jobs,
)
from .writes import (
    ALBUM_ADD_BATCH, ALBUM_REMOVE_BATCH, ASSET_WRITE_BATCH, ATOMIC_ERROR, NOT_ACKNOWLEDGED, RETRYABLE_RECORD_ERRORS,
    UNAVAILABLE, NotConfirmed, WritesUnavailable, add_batch_to_album, album_title_ok, busy_code, create_album,
    delete_album, remove_batch_from_album, update_assets,
)

ASSET_WRITE_MAX = 500  # photos one set_favorite or delete_asset takes; the UI offers no more
ALBUM_ADD_MAX = 500  # photos one album_add takes; the UI never proposes more
SHARED_ALBUM_ADD_MAX = 500  # photos one shared_album_add takes
ALBUM_REMOVE_MAX = 500  # photos one album_remove or shared_album_remove takes
_UPLOAD_POSTS = object()  # holds the shared_album_add slot for the posts that wait for uploads: no request's id
# How long a post's processing in iCloud is waited for (on a real account: seconds), and how often it is asked about.
SHARED_POST_WAIT_S = 120.0
SHARED_POST_VIDEO_WAIT_S = 900.0
SHARED_POST_POLL_S = 2.0
POSTING_DIR = "posting"  # in the cache's folder: the file being posted


class CloudKitWriting:
    """iCloud write orchestration mixed into SyncServer."""

    def _start_write(self, name: str, write: Callable[..., None], *args: Any) -> threading.Thread:
        """Run a change that the user has confirmed on a thread of its own. The server stays until it has
        ended, also without the app and whatever `work_after_close` and the pause say, unless iCloud refuses
        the session (_changing): it is the rest of what was asked for, and it ends by itself, as each
        request and its tries do (#784). Its command is one of hub.py's CHANGE_COMMANDS."""
        def run() -> None:
            try:
                write(*args)
            finally:
                with self._writes_lock:
                    self._writes_running -= 1
                self._on_settled()  # last: with the app gone the server may end now

        thread = threading.Thread(target=run, daemon=True, name=name)
        with self._writes_lock:
            self._writes_running += 1  # as the command is taken: before the app's leaving is
        try:
            thread.start()
        except BaseException:
            with self._writes_lock:
                self._writes_running -= 1
            raise
        return thread

    def _start_asset_write(self, msg: dict[str, Any]) -> None:
        """``set_favorite`` or ``delete_asset``, for one photo or many."""
        deletion = msg["cmd"] == "delete_asset"
        reply = {"event": "delete_result" if deletion else "favorite_result", "id": msg.get("id"),
                 "source_id": msg.get("source_id"), **({} if deletion else {"favorite": msg.get("favorite")})}
        ids = msg.get("asset_ids")
        code = ""
        if (msg.get("source_id") != "icloud" or not isinstance(ids, list) or not 0 < len(ids) <= ASSET_WRITE_MAX
                or not all(isinstance(i, str) and i for i in ids)
                or not (deletion or type(msg.get("favorite")) is bool)):
            code = "invalid_request"
        elif not self.capabilities()["canDelete" if deletion else "canFavorite"]:
            code = "writes_unavailable"
        else:
            with self._favorite_lock:
                if self._asset_write_busy or self._stop_event.is_set():
                    code = "write_busy"
                else:
                    self._asset_write_busy = True
                    self._asset_write_thread = self._start_write(
                        "chitra-asset-write", self._write_assets, reply, list(dict.fromkeys(ids)))
        if code:
            self._emit({**reply, "ok": False, "code": code, "done": [], "failed": []})

    def _write_assets(self, reply: dict[str, Any], ids: list[str]) -> None:
        """Favorite, unfavorite or delete photos, a batch of one library at a time.

        Every photo ends in ``done`` (iCloud confirmed it, and the catalog has it) or in
        ``failed``. As with an album add, the first request that fails as a whole, or whose
        answer leaves a photo out, ends the run: nothing iCloud may have taken is sent again.
        """
        deletion = reply["event"] == "delete_result"
        field, value = ("isDeleted", 1) if deletion else ("isFavorite", int(reply["favorite"]))
        capability = "canDelete" if deletion else "canFavorite"
        what = "Delete" if deletion else "Favorite"
        done: list[str] = []
        failed: dict[str, str] = {}
        refusal: Exception | None = None
        session = self._current_session()  # before any request
        api = session[0]
        began = recording.clock()

        def record(zone_name: str, confirmed: list[str]) -> None:
            with self._favorite_lock:
                if self._stop_event.is_set():  # shutting down, or this catalog is someone else's now
                    return
                if deletion:
                    self.db.mark_assets_deleted(confirmed)
                else:
                    self.db.set_assets_favorite(confirmed, bool(value))
                if self._favorite_sync_active:
                    keys = [(zone_name, i) for i in confirmed]
                    if deletion:
                        self._deleted_overrides.update(keys)
                    else:
                        self._favorite_overrides.update(dict.fromkeys(keys, bool(value)))
            done.extend(confirmed)

        try:
            zones: dict[str, list[str]] = {}
            for asset_id in ids:
                if info := self.db.lookup_asset_zone(asset_id, "icloud"):
                    zones.setdefault(info["zone_name"], []).append(asset_id)
                else:
                    failed[asset_id] = "unavailable"
            libraries = {lib.zone_id.get("zoneName"): lib for lib in self._ensure_libraries().values()} if zones else {}
            for zone_name in [z for z in zones if z not in libraries]:
                self._log(f"{what} write: iCloud library unavailable")
                failed.update(dict.fromkeys(zones.pop(zone_name), "unavailable"))
            for zone_name, batch in [(z, wanted[at:at + ASSET_WRITE_BATCH]) for z, wanted in zones.items()
                                     for at in range(0, len(wanted), ASSET_WRITE_BATCH)]:
                refused = update_assets(
                    libraries[zone_name], batch, field, value, on_done=lambda got, z=zone_name: record(z, got),
                    authorize=lambda: self._api is api and self.capabilities()[capability]
                    and not self._stop_event.is_set())
                if refused:
                    self._log(f"{what} write: iCloud didn't take {len(refused)} photos: "
                              f"{', '.join(sorted(set(refused.values())))}")
                codes = {NOT_ACKNOWLEDGED: "not_confirmed", UNAVAILABLE: "unavailable"}
                failed.update({i: codes.get(code, "refused") for i, code in refused.items()})
                if NOT_ACKNOWLEDGED in refused.values():
                    break
        except Exception as exc:
            refusal = exc
            self._log(f"{what} write failed: {exc}")
        finally:
            confirmed = set(done)
            for asset_id in ids:
                if asset_id not in confirmed:
                    failed.setdefault(asset_id, "not_confirmed")
            try:
                if done and not self._stop_event.is_set():
                    self._note_catalog_change(0, 0 if deletion else len(done), len(done) if deletion else 0)
                    self._flush_catalog_batch()
                    if deletion and self.db.held_deletions() != self._held_announced:  # some were among them
                        self._announce_held_deletions(notify=False)
            except Exception as exc:  # iCloud and the catalog have them either way: still answer
                self._log(f"{what} write: could not announce the change: {exc}")
            with self._favorite_lock:
                self._asset_write_busy = False
            recording.timed("icloud_write", began, kind="delete" if deletion else "favorite", n=len(ids),
                            done=len(done), failed=len(failed), error=type(refusal).__name__ if refusal else None)
            self._emit({**reply, "ok": not failed,
                        **({"code": "delete_failed" if deletion else "favorite_failed"} if failed else {}),
                        "done": done, "failed": [{"asset_id": i, "code": c} for i, c in failed.items()]})
            if refusal:
                # After the answer: the UI gives a write up when the session ends, and would
                # call photos failed that iCloud took. A replaced session's: the write just failed.
                self._report_refused(session, refusal)

    def _start_album_create(self, msg: dict[str, Any]) -> None:
        reply = {"event": "album_created", "id": msg.get("id"), "title": msg.get("title")}
        if not album_title_ok(msg.get("title")):
            self._emit({**reply, "ok": False, "code": "invalid_request"})
            return
        if not self.capabilities()["canAlbums"]:
            self._emit({**reply, "ok": False, "code": "writes_unavailable"})
            return
        with self._favorite_lock:
            if self._album_create_busy or self._stop_event.is_set():
                self._emit({**reply, "ok": False, "code": "write_busy"})
                return
            self._album_create_busy = True
        try:
            self._start_write("chitra-album-create", self._write_album_create, reply)
        except BaseException:
            with self._favorite_lock:
                self._album_create_busy = False  # nothing was sent; the error goes back as command_failed
            raise

    def _write_album_create(self, reply: dict[str, Any]) -> None:
        result = {**reply, "ok": False, "code": "album_create_failed"}
        session = self._current_session()  # before any request
        api = session[0]
        began = recording.clock()
        try:
            lib = self._uploader._personal_library()
            if lib is None:
                raise ValueError("iCloud library unavailable")
            album_id = create_album(
                lib, reply["title"],
                authorize=lambda: self._api is api and self.capabilities()["canAlbums"]
                and not self._stop_event.is_set(),
                recovered=lambda gaps: self._log("Album create: iCloud's reply lacked or differed in "
                                                 f"{', '.join(gaps)}; found the album stored as sent"))
            if self._retired:  # signed out meanwhile: this catalog is someone else's now
                return
            self.db.add_created_album(album_id, reply["title"])
            self._emit({"event": "albums_updated"})
            result = {**reply, "ok": True, "album_id": album_id}
        except Exception as exc:
            self._report_refused(session, exc)  # never retried: iCloud may have made the album
            self._log(f"Album create failed: {exc}")
        finally:
            with self._favorite_lock:
                self._album_create_busy = False
            recording.timed("icloud_write", began, kind="album_create", n=1, done=int(result["ok"]),
                            failed=int(not result["ok"]))
            self._emit(result)

    def _start_album_add(self, msg: dict[str, Any]) -> None:
        reply = {"event": "album_added", "id": msg.get("id"), "album_id": msg.get("album_id")}
        album_id, ids = msg.get("album_id"), msg.get("asset_ids")
        code = ""
        if (not isinstance(album_id, str) or not album_id or not isinstance(ids, list)
                or not 0 < len(ids) <= ALBUM_ADD_MAX or not all(isinstance(i, str) and i for i in ids)):
            code = "invalid_request"
        elif not self.capabilities()["canAlbums"]:
            code = "writes_unavailable"
        else:
            with self._favorite_lock:
                if self._album_add_busy or self._album_delete_busy or self._stop_event.is_set():
                    code = "write_busy"
                elif not self.db.upload_album(album_id):  # asked here: a delete may have just ended
                    code = "album_unavailable"
                else:
                    self._album_add_busy = True
        if code:
            self._emit({**reply, "ok": False, "code": code, "added": [], "failed": []})
            return
        try:
            with self._waiting_lock:  # as the add is accepted: a Cancel Adding from now on covers it
                cancels = self._waiting_cancels
            self._start_write("chitra-album-add", self._write_album_add, reply, list(dict.fromkeys(ids)), cancels)
        except BaseException:
            with self._favorite_lock:
                self._album_add_busy = False  # nothing was sent; the error goes back as command_failed
            raise

    def _write_album_add(self, reply: dict[str, Any], ids: list[str], cancels: int) -> None:
        """Put photos of the Personal or the Shared Library in an album of the Personal library, a
        batch at a time. The relation goes to the Personal zone for both, and only for photos that
        have a record there: a Shared Library photo may have none yet (#684). Such a photo waits,
        and a later sync adds it (#686, ``_add_waiting``).

        Every photo ends in ``added`` (iCloud confirmed it, and it is in the catalog), ``waiting``
        or ``failed``. The first request that fails as a whole, or whose answer leaves a photo out,
        ends the run: nothing that iCloud may have taken is sent again, and the rest is left out.
        """
        album_id = reply["album_id"]
        added: list[str] = []
        waiting: list[str] = []
        failed: dict[str, str] = {}
        session = self._current_session()  # before any request
        api = session[0]
        began = recording.clock()

        def record(confirmed: list[str]) -> None:
            added.extend(confirmed)
            if not self._retired:  # signed out meanwhile: this catalog is someone else's now
                self.db.add_album_members(album_id, confirmed)

        def leave_out(unavailable: list[str]) -> None:
            if not unavailable:
                return
            later = self.db.in_shared_library(unavailable)  # else it was deleted
            with self._waiting_lock:
                if self._waiting_cancels != cancels:  # Cancel Adding came since: nothing waits again
                    later = set()
                elif later and not self._retired:
                    self.db.wait_to_add(album_id, [i for i in unavailable if i in later])
            waiting.extend(i for i in unavailable if i in later)
            failed.update({i: "not_addable" for i in unavailable if i not in later})
            self._log(f"Album add: {len(unavailable)} photos have no live record in the Personal zone; not sent,"
                      f" {len(later)} of them wait for one")

        try:
            mine = self.db.album_candidates(ids)
            failed = {i: "not_addable" for i in ids if i not in mine}
            wanted = [i for i in ids if i in mine]
            lib = self._uploader._personal_library() if wanted else None
            if wanted and lib is None:
                raise ValueError("iCloud library unavailable")
            for start in range(0, len(wanted), ALBUM_ADD_BATCH):
                refused = add_batch_to_album(
                    lib, wanted[start:start + ALBUM_ADD_BATCH], album_id, on_added=record,
                    on_unavailable=leave_out,
                    authorize=lambda: self._api is api and self.capabilities()["canAlbums"]
                    and not self._stop_event.is_set(),
                    on_busy=lambda code: self._log(f"Album add: iCloud was busy ({code}); sending again shortly"))
                if refused:
                    self._log(f"Album add: iCloud didn't take {len(refused)} photos: {', '.join(sorted(set(refused.values())))}")
                failed.update({i: "not_confirmed" if code == NOT_ACKNOWLEDGED else "refused"
                               for i, code in refused.items()})
                if NOT_ACKNOWLEDGED in refused.values():
                    break
        except Exception as exc:
            self._report_refused(session, exc)
            self._log(f"Album add stopped: {exc}")
        finally:
            for asset_id in ids:
                if asset_id not in failed and asset_id not in added and asset_id not in waiting:
                    failed[asset_id] = "not_confirmed"
            recording.timed("icloud_write", began, kind="album_add", n=len(ids), done=len(added), failed=len(failed))
            try:
                if not self._retired:
                    # This add decides for a photo that waited already: one sent now is never sent again.
                    # Before the slot is free, or a pass of _add_waiting could send it once more.
                    self.db.stop_waiting(album_id, [i for i in ids if i not in waiting])
            except Exception as exc:
                self._log(f"Album add: could not settle the photos that waited: {exc}")
            with self._favorite_lock:
                self._album_add_busy = False
            try:
                if added and not self._retired:
                    self.db.refresh_album_summaries("icloud", [album_id])
                    self._emit({"event": "albums_updated"})
            except Exception as exc:  # the photos are in the album either way: still answer
                self._log(f"Album add: could not refresh the album: {exc}")
            self._announce_waiting()
            self._emit({**reply, "ok": not failed, **({"code": "album_add_failed"} if failed else {}),
                        "added": added, "waiting": waiting,
                        "failed": [{"asset_id": i, "code": c} for i, c in failed.items()]})

    def _add_waiting(self) -> None:
        """Once a sync has read every photo and album: add the photos that wait for a record in the
        Personal zone (#686), through the same requests as ``album_add``. Those still without one go
        on waiting for the next sync, as do those the pass never sent: it stops at Cancel Adding, a
        pause, a session's end, or the app's leaving unless its work goes on (`work_after_close`).
        Those iCloud still turned down as busy after the last try wait too, and the pass ends there.
        Those that can't be added any more (deleted, hidden, the album gone), and those iCloud
        refused or may have taken without saying so, wait no more: nothing is ever sent twice.
        Takes turns with ``album_add``, ``album_remove`` and ``album_delete``; if one runs, the next
        sync tries again. Nothing else starts this: a photo may wait for hours, and that keeps no
        process running."""
        try:
            waiting = self.db.waiting_adds()
        except sqlite3.Error as exc:  # the next sync tries again
            self._log(f"Could not read the photos waiting to be added: {exc}")
            return
        if not waiting or not self.capabilities()["canAlbums"] or not self._may_write_waiting():
            return
        with self._favorite_lock:
            if self._album_add_busy or self._album_delete_busy or self._stop_event.is_set():
                return
            self._album_add_busy = True
        with self._state_lock:
            if self._sync_running:  # work after the photos are read, as the backfills: a sync asked for now runs next
                self._sync_backfilling = True
        session = self._current_session()  # before any request
        api = session[0]
        with self._waiting_lock:
            cancels = self._waiting_cancels

        def authorize() -> bool:
            return (self._api is api and self.capabilities()["canAlbums"] and not self._stop_event.is_set()
                    and not self._sync_stopping() and self._waiting_cancels == cancels and self._may_write_waiting())

        changed: set[str] = set()
        try:
            lib = self._uploader._personal_library()
            if lib is None:
                return
            for album_id, ids in waiting.items():
                for start in range(0, len(ids), ALBUM_ADD_BATCH):
                    if not authorize():
                        return
                    # Asked again before each request: what changed meanwhile counts.
                    chunk = self.db.still_waiting(album_id, ids[start:start + ALBUM_ADD_BATCH])
                    if not chunk:
                        continue
                    if not self.db.upload_album(album_id):
                        self.db.stop_waiting(album_id, ids[start:])
                        self._log("Album add: waiting photos dropped, their album takes none any more")
                        break
                    mine = self.db.album_candidates(chunk)
                    if gone := [i for i in chunk if i not in mine]:
                        self.db.stop_waiting(album_id, gone)
                        self._log(f"Album add: {len(gone)} waiting photos dropped, they can't be added any more")
                    batch = [i for i in chunk if i in mine]
                    if batch and not self._add_waiting_batch(lib, album_id, batch, authorize, changed):
                        return
        except Exception as exc:
            if not hasattr(exc, "chitra_session"):  # else a discovery's own
                exc.chitra_session = session  # type: ignore[attr-defined]  # a refusal ends the session that was asked
            if not self._sync_lost_session(exc):  # a refusal ends the sync: nothing after asks a refused session
                self._log(f"Adding the waiting photos stopped: {exc}")
        finally:
            with self._favorite_lock:
                self._album_add_busy = False
            try:
                if changed and not self._retired:
                    self.db.refresh_album_summaries("icloud", sorted(changed))
                    self._emit({"event": "albums_updated"})
            except Exception as exc:  # the photos are in the albums either way
                self._log(f"Album add: could not refresh the albums: {exc}")
            self._announce_waiting()

    def _may_write_waiting(self) -> bool:
        """Whether the pass may write now: while the app is here, or once it has left only if its work
        is to go on, as the uploads (`work_after_close`), or a guest's sync hands its passes on."""
        return self._app_here or self._app_work_goes_on or self._guest_passes_go_on

    def _add_waiting_batch(self, lib: Any, album_id: str, batch: list[str], authorize: Callable[[], bool],
                           changed: set[str]) -> bool:
        """One request of ``_add_waiting``; False when the pass ends: iCloud may have taken photos
        that its answer left out."""
        settled: set[str] = set()  # added, or still without a record
        looked_up = False

        def record(confirmed: list[str]) -> None:
            settled.update(confirmed)
            changed.add(album_id)
            if not self._retired:  # signed out meanwhile: this catalog is someone else's now
                self.db.add_album_members(album_id, confirmed)
                self.db.stop_waiting(album_id, confirmed)

        def found(unavailable: list[str]) -> None:
            nonlocal looked_up
            looked_up = True  # the others are sent next
            settled.update(unavailable)  # they go on waiting

        try:
            refused = add_batch_to_album(
                lib, batch, album_id, on_added=record, on_unavailable=found, authorize=authorize,
                on_busy=lambda code: self._log(f"Album add: iCloud was busy ({code}); sending again shortly"))
        except WritesUnavailable as exc:  # those never sent wait on; one iCloud refused before doesn't
            if not self._retired:
                self.db.stop_waiting(album_id, [i for i in batch if i not in settled and i not in exc.unsent])
            raise
        except Exception as exc:
            if busy_code(exc) is not None:  # turned down as busy on the last try: nothing was written
                self._log("Album add: iCloud was still busy; the waiting photos wait for the next sync")
                return False
            if looked_up and not self._retired:  # iCloud may have taken them
                self.db.stop_waiting(album_id, [i for i in batch if i not in settled])
            raise
        busy = [i for i, code in refused.items() if code in RETRYABLE_RECORD_ERRORS or code == ATOMIC_ERROR]
        if refused and not self._retired:
            self.db.stop_waiting(album_id, [i for i in refused if i not in busy])  # the busy ones weren't written
            self._log(f"Album add: iCloud didn't take {len(refused)} waiting photos:"
                      f" {', '.join(sorted(set(refused.values())))}")
        return NOT_ACKNOWLEDGED not in refused.values() and not busy  # busy: the next sync tries again

    def _announce_waiting(self, *, again: bool = False) -> None:
        """Tell the UI which photos wait to be added (#686) when that changed, or ``again``."""
        if self._retired:
            return
        with self._waiting_lock:
            try:
                albums = [{"album_id": album_id, "count": len(ids)} for album_id, ids in self.db.waiting_adds().items()]
            except sqlite3.Error as exc:
                self._log(f"Could not read the photos waiting to be added: {exc}")
                return
            if albums == self._waiting_announced and not again:
                return
            self._waiting_announced = albums
            self._emit({"event": "album_waiting", "count": sum(a["count"] for a in albums), "albums": albums})

    def _start_album_delete(self, msg: dict[str, Any]) -> None:
        album_id = msg.get("album_id")
        reply = {"event": "album_deleted", "id": msg.get("id"), "album_id": album_id}
        code = ""
        if not isinstance(album_id, str) or not album_id:
            code = "invalid_request"
        elif not self.capabilities()["canAlbums"]:
            code = "writes_unavailable"
        else:
            with self._favorite_lock:
                # Adds, removals and deletes take turns: photos may be on their way into this very album.
                if self._album_delete_busy or self._album_add_busy or self._stop_event.is_set():
                    code = "write_busy"
                elif not self.db.upload_album(album_id):  # nor a folder or a Shared Album: only what takes photos
                    code = "album_unavailable"
                else:
                    self._album_delete_busy = True
                    try:
                        self._album_delete_thread = self._start_write(  # shutdown() waits for it
                            "chitra-album-delete", self._write_album_delete, reply)
                    except BaseException:
                        self._album_delete_busy = False  # nothing was sent; the error goes back as command_failed
                        raise
        if code:
            self._emit({**reply, "ok": False, "code": code})

    def _write_album_delete(self, reply: dict[str, Any]) -> None:
        """Delete a user album in iCloud, then in the catalog. No photo changes."""
        result = {**reply, "ok": False, "code": "album_delete_failed"}
        session = self._current_session()  # before any request
        api = session[0]
        began = recording.clock()
        try:
            lib = self._uploader._personal_library()
            if lib is None:
                raise ValueError("iCloud library unavailable")
            delete_album(lib, reply["album_id"],
                         authorize=lambda: self._api is api and self.capabilities()["canAlbums"]
                         and not self._stop_event.is_set())
            result["code"] = "not_confirmed"  # gone in iCloud, whatever comes of the catalog
            if self._retired:  # signed out meanwhile: this catalog is someone else's now
                return
            self.db.delete_album(reply["album_id"])  # and the photos that waited for it
            self._emit({"event": "albums_updated"})
            self._announce_waiting()
            result = {**reply, "ok": True}
        except NotConfirmed as exc:
            result["code"] = "not_confirmed"
            if isinstance(exc.__cause__, Exception):
                self._report_refused(session, exc.__cause__)
            self._log(f"Album delete not confirmed: {exc}")
        except Exception as exc:
            self._report_refused(session, exc)
            self._log(f"Album delete failed: {exc}")
        finally:
            with self._favorite_lock:
                self._album_delete_busy = False
            recording.timed("icloud_write", began, kind="album_delete", n=1, done=int(result["ok"]),
                            failed=int(not result["ok"]), error=result.get("code"))
            self._emit(result)

    def _start_album_remove(self, msg: dict[str, Any]) -> None:
        album_id, ids = msg.get("album_id"), msg.get("asset_ids")
        reply = {"event": "album_removed", "id": msg.get("id"), "album_id": album_id}
        code = ""
        if not self._removal_ok(album_id, ids):
            code = "invalid_request"
        elif not self.capabilities()["canAlbums"]:
            code = "writes_unavailable"
        else:
            with self._favorite_lock:
                if self._album_add_busy or self._album_delete_busy or self._stop_event.is_set():
                    code = "write_busy"
                elif not self.db.upload_album(album_id):  # asked here: a delete may have just ended
                    code = "album_unavailable"
                else:
                    self._album_add_busy = True
                    try:
                        self._album_remove_thread = self._start_write(  # shutdown() waits for it
                            "chitra-album-remove", self._write_album_remove, reply, list(dict.fromkeys(ids)))
                    except BaseException:
                        self._album_add_busy = False  # nothing was sent; the error goes back as command_failed
                        raise
        if code:
            self._emit({**reply, "ok": False, "code": code, "removed": [], "failed": []})

    @staticmethod
    def _removal_ok(album_id: Any, ids: Any) -> bool:
        """Whether an album_remove or shared_album_remove is well formed."""
        return (isinstance(album_id, str) and bool(album_id) and isinstance(ids, list)
                and 0 < len(ids) <= ALBUM_REMOVE_MAX and all(isinstance(i, str) and i for i in ids))

    def _write_album_remove(self, reply: dict[str, Any], ids: list[str]) -> None:
        """Take photos out of a user album in iCloud, then in the catalog, a batch at a time. The
        photos stay in the library.

        Every photo ends in ``removed`` (iCloud confirmed it, and the catalog has it) or ``failed``.
        As with an album add, the first request that fails as a whole, or whose answer leaves a photo
        out, ends the run.
        """
        album_id = reply["album_id"]
        removed: list[str] = []
        failed: dict[str, str] = {}
        refusal: Exception | None = None
        session = self._current_session()  # before any request
        api = session[0]
        began = recording.clock()

        def record(confirmed: list[str]) -> None:
            if not self._retired:  # signed out meanwhile: this catalog is someone else's now
                self.db.remove_album_members("icloud", album_id, confirmed)
            removed.extend(confirmed)

        try:
            lib = self._uploader._personal_library()
            if lib is None:
                raise ValueError("iCloud library unavailable")
            for start in range(0, len(ids), ALBUM_REMOVE_BATCH):
                refused = remove_batch_from_album(
                    lib, ids[start:start + ALBUM_REMOVE_BATCH], album_id, on_removed=record,
                    authorize=lambda: self._api is api and self.capabilities()["canAlbums"]
                    and not self._stop_event.is_set(),
                    on_busy=lambda code: self._log(f"Album remove: iCloud was busy ({code}); sending again shortly"))
                if refused:
                    self._log(f"Album remove: iCloud didn't take {len(refused)} photos:"
                              f" {', '.join(sorted(set(refused.values())))}")
                failed.update({i: "not_confirmed" if code == NOT_ACKNOWLEDGED else "refused"
                               for i, code in refused.items()})
                if NOT_ACKNOWLEDGED in refused.values():
                    break
        except Exception as exc:
            refusal = exc
            self._log(f"Album remove stopped: {exc}")
        finally:
            with self._favorite_lock:
                self._album_add_busy = False
            self._announce_waiting()  # one that waited to be added no longer does
            self._answer_removal(reply, ids, removed, failed, began, session, refusal)

    def _answer_removal(self, reply: dict[str, Any], ids: list[str], removed: list[str], failed: dict[str, str],
                        began: int, session: Session, refusal: Exception | None) -> None:
        """The end of an album_remove or shared_album_remove: every photo that isn't in ``removed`` has
        failed, as ``not_confirmed`` if ``failed`` doesn't say otherwise."""
        done = set(removed)
        failed = {i: failed.get(i, "not_confirmed") for i in ids if i not in done}
        kind = "album_remove" if reply["event"] == "album_removed" else "shared_album_remove"
        recording.timed("icloud_write", began, kind=kind, n=len(ids), done=len(removed), failed=len(failed),
                        error=type(refusal).__name__ if refusal else None)
        if removed:
            self._emit({"event": "albums_updated"})
        self._emit({**reply, "ok": not failed, **({"code": f"{kind}_failed"} if failed else {}), "removed": removed,
                    "failed": [{"asset_id": i, "code": code} for i, code in failed.items()]})
        if refusal:
            # After the answer, as in _write_assets: the UI gives a write up when the session ends.
            self._report_refused(session, refusal)

    def _start_shared_album_add(self, msg: dict[str, Any]) -> None:
        reply = {"event": "shared_album_added", "id": msg.get("id"), "album_id": msg.get("album_id")}
        album_id, ids = msg.get("album_id"), msg.get("asset_ids")
        cancelled = threading.Event()
        code = ""
        if (not isinstance(album_id, str) or not album_id or not isinstance(ids, list)
                or not 0 < len(ids) <= SHARED_ALBUM_ADD_MAX or not all(isinstance(i, str) and i for i in ids)):
            code = "invalid_request"
        elif not self.capabilities()["canSharedAlbums"]:
            code = "writes_unavailable"
        elif not self.db.takes_posts(album_id):
            code = "album_unavailable"
        else:
            with self._favorite_lock:
                if self._shared_album_add is not None or self._stop_event.is_set():
                    code = "write_busy"
                else:
                    self._shared_album_add = (msg.get("id"), cancelled)
        if code:
            self._emit({**reply, "ok": False, "code": code, "added": [], "failed": []})
            return
        try:
            threading.Thread(target=self._write_shared_album_add, args=(reply, list(dict.fromkeys(ids)), cancelled),
                             daemon=True, name="chitra-shared-album-add").start()
        except BaseException:
            with self._favorite_lock:
                self._shared_album_add = None  # nothing was sent; the error goes back as command_failed
            raise

    def _write_shared_album_add(self, reply: dict[str, Any], ids: list[str], cancelled: threading.Event) -> None:
        """Post photos and videos of the library to a Shared Album, one at a time (``_post_run``), and
        answer the app's command."""
        session = self._current_session()  # before any request
        added: list[str] = []
        failed: dict[str, str] = {}
        closed = False
        refusal: Exception | None = None
        owed = None
        try:
            added, failed, closed, refusal = self._post_run(reply["album_id"], ids, request_id=reply["id"],
                                                            cancelled=cancelled, session=session)
        finally:
            for asset_id in ids:
                if asset_id not in added:
                    failed.setdefault(asset_id, "not_sent")
            with self._favorite_lock:
                self._shared_album_add = None
                owed, self._posts_owed = self._posts_owed, None
            code = "album_unavailable" if closed else "shared_album_add_failed"
            self._emit({**reply, "ok": not failed, **({"code": code} if failed else {}),
                        "added": added, "failed": [{"asset_id": i, "code": failed[i]} for i in ids if i in failed]})
            try:
                if refusal:
                    # After the answer, as in _write_assets: the UI gives a write up when the session ends.
                    self._report_refused(session, refusal)
            finally:
                if owed is not None:  # the posts that waited for this run
                    self._start_post_waiting(read_since_ms=owed)
                self._work_ended()  # last: with the app gone the server may end now

    def _post_run(self, album_id: str, ids: list[str], *, request_id: Any, cancelled: threading.Event,
                  session: Session, from_upload: bool = False,
                  may_write: Callable[[], bool] | None = None,
                  before_commit: Callable[[str], bool] | None = None) -> tuple[list[str], dict[str, str], bool, Exception | None]:
        """Post photos and videos of the library to a Shared Album, one at a time: of a
        ``shared_album_add``, or of the posts that waited for their uploads (``from_upload``, #670).

        Returns the photos added (iCloud took the post and processed it), the others with their codes,
        whether the album is gone or takes no posts any more, and what ended the run if it failed.
        Other people see a post, so none is ever sent again: after a failure that leaves open whether
        one was taken, the run ends. ``may_write``: whether posts may go out once the app has left.
        ``before_commit(asset_id)`` is asked right before the request that makes a photo's post
        (``post_file``); with False it isn't sent, and the photo fails as ``not_sent``. With it, a
        photo that fails before it is asked is ``not_sent`` too: asking for the upload URL or sending
        the bytes makes no post, so it neither reads the album again nor starts a sync.
        """
        added: list[str] = []
        failed: dict[str, str] = {}
        rest = "not_sent"  # the code of the photos that the run doesn't get to
        closed = False  # the album is gone, or takes no posts any more
        refusal: Exception | None = None
        api = session[0]
        with self._state_lock:
            shared_lib = self._shared_stream_lib if self._api is api else None

        def usable() -> bool:
            return (self._api is api and self.capabilities()["canSharedAlbums"]
                    and not self._stop_event.is_set())

        try:
            mine = self.db.album_candidates(ids)
            failed = {i: "not_addable" for i in ids if i not in mine}
            wanted = [i for i in ids if i in mine]
            album = None
            if wanted and usable():
                album = self._album_to_post_to(shared_lib, album_id)
                closed = album is None
            if album is not None:
                progress = {"event": "shared_album_progress", "id": request_id, "album_id": album_id,
                            "total": len(wanted), **({"from_upload": True} if from_upload else {})}
                self._emit({**progress, "done": 0})

                def settle(asset_id: str, code: str) -> None:
                    if code:
                        failed[asset_id] = code
                    else:
                        added.append(asset_id)
                    self._emit({**progress, "done": len(added) + len(failed) - (len(ids) - len(wanted))})

                with self._posting_folder() as folder:
                    rest = self._post_each(album, wanted, folder, settle, usable, cancelled, may_write, before_commit)
                if rest == "album_unavailable":
                    rest, closed = "not_sent", True
        except Exception as exc:
            refusal = exc
            # Not its text, which can quote what iCloud answered.
            status = getattr(exc, "code", None)
            self._log(f"Shared Album post: stopped by {type(exc).__name__}{f' (HTTP {status})' if status else ''}")
        finally:
            taken = set(added)
            for asset_id in ids:
                if asset_id not in taken:
                    failed.setdefault(asset_id, rest)
            if failed:
                counts = collections.Counter(failed.values())
                self._log("Shared Album post: not added: " + ", ".join(f"{n} {code}" for code, n in counts.items()))
            posted = bool(added) or "not_confirmed" in failed.values()  # something is there, or may be
            if closed:
                self._log("Shared Album post: the album is gone or takes no posts any more")
            if not self._retired:  # signed out meanwhile: this catalog is someone else's now
                if closed or posted or refusal is not None:
                    self._invalidate_shared_albums_freshness()
                try:
                    if closed:
                        self.db.stop_posts(album_id)
                        self._emit({"event": "albums_updated"})
                    if posted:
                        self.db.read_shared_album_again(album_id)
                except Exception as exc:  # the next listing says it again: still answer
                    self._log(f"Shared Album post: could not update the catalog: {type(exc).__name__}")
            if posted and refusal is None and usable():
                try:
                    self._show_posts(shared_lib, album_id, lambda: not usable())
                except Exception as exc:  # the posts are there either way: still answer
                    refusal = exc
                    self._log(f"Shared Album post: could not read the album again: {type(exc).__name__}")
            if posted and refusal and not _is_refusal(refusal) and usable():
                try:
                    # Not asked for here, where a dead connection would hold up the answer.
                    self._sync_after_upload()
                except Exception as exc:  # the next sync reads the album anyway: still answer
                    self._log(f"Shared Album post: could not start a sync: {type(exc).__name__}")
        return added, failed, closed, refusal

    def _start_post_waiting(self, *, read_since_ms: int = 0) -> None:
        """Post the photos that were uploaded to be posted to a Shared Album (#670), on a thread of its
        own: when the upload queue has nothing left to send now, and after each sync. ``read_since_ms``:
        when the sync that read every library began, so that a photo queued before it that the catalog
        still lacks won't come. Takes turns with ``shared_album_add``: if one runs, this pass runs once
        it has ended. Nothing else starts it, and waiting posts keep no server running."""
        try:
            if not self.db.waiting_posts():
                return
        except sqlite3.Error as exc:  # the next sync tries again
            self._log(f"Could not read the photos waiting to be posted: {type(exc).__name__}")
            return
        if not self.capabilities()["canSharedAlbums"] or not self._may_write_waiting():
            return
        cancelled = threading.Event()  # nobody stops it but the end of the session or the sidecar
        with self._favorite_lock:
            if self._stop_event.is_set():
                return
            if self._shared_album_add is not None:
                self._posts_owed = max(self._posts_owed or 0, read_since_ms)
                return
            self._shared_album_add = (_UPLOAD_POSTS, cancelled)
        try:
            threading.Thread(target=self._post_waiting, args=(read_since_ms, cancelled), daemon=True,
                             name="chitra-post-waiting").start()
        except Exception as exc:  # nothing was sent: the next sync tries again
            with self._favorite_lock:
                self._shared_album_add = None
            self._log(f"Could not start posting the waiting photos: {type(exc).__name__}")

    def _post_waiting(self, read_since_ms: int, cancelled: threading.Event) -> None:
        """One pass of the posts that wait for their uploads (#670), a Shared Album at a time, in
        batches as ``shared_album_add`` takes them. Each photo leaves the list right before the request
        that makes its post, so none is posted twice, even after a crash. One the run didn't get to
        waits on, and so does one whose post failed before that request, and one the catalog doesn't
        have yet, unless a sync that read every library since its upload didn't bring it. An album
        waits while files dropped on it are still to be uploaded: two copies of one photo, say, are
        then one post. Its answers go to the app as ``from_upload``; an album's last in the pass is
        ``last``, whatever ends its part, so the app knows where its account of the pass ends."""
        session = self._current_session()  # before any request
        api = session[0]
        refusal: Exception | None = None
        owed = None
        # The batch under way, until it is answered: its album, photos, those taken off the list, those
        # added, and the album's photos after it.
        open_batch: tuple[str, list[str], set[str], list[str], list[str]] | None = None
        # An album whose answers so far weren't its last: its id, and the photos it didn't get to, which wait.
        unended: tuple[str, list[str]] | None = None

        def may_go_on() -> bool:
            return (self._api is api and self.capabilities()["canSharedAlbums"] and not self._stop_event.is_set()
                    and self._may_write_waiting())

        def entries(failed: dict[str, str]) -> list[dict[str, str]]:
            # Each with its file's name, which the app says: the user dropped files, not photos.
            try:
                names = self.db.file_names(failed) if failed else {}
            except sqlite3.Error:  # still answer: the app counts them instead
                names = {}
            return [{"asset_id": i, "code": c, **({"filename": names[i]} if i in names else {})}
                    for i, c in failed.items()]

        def answer(album_id: str, added: list[str], failed: dict[str, str], code: str, *,
                   waiting: list[str] | None = None, last: bool = True) -> None:
            self._emit({"event": "shared_album_added", "id": None, "album_id": album_id, "from_upload": True,
                        "ok": not failed, **({"code": code} if failed else {}), "added": added,
                        "failed": entries(failed), "waiting": waiting or [], "last": last})

        def end_album() -> None:  # its answers so far weren't its last: one more says so
            nonlocal unended
            if unended is not None:
                album_id, rest = unended
                unended = None
                answer(album_id, [], {}, "", waiting=rest)

        try:
            for album_id, queued in self.db.waiting_posts().items():
                ids = list(queued)
                for start in range(0, len(ids), SHARED_ALBUM_ADD_MAX):
                    if not may_go_on():
                        return
                    if self.db.uploads_to_post(album_id):
                        break  # the end of the upload queue starts the next pass
                    if not self.db.takes_posts(album_id):
                        if dropped := self.db.drop_waiting_posts(album_id):
                            answer(album_id, [], dict.fromkeys(dropped, "not_sent"), "album_unavailable")
                            unended = None
                            self._log("Shared Album post: waiting photos dropped, their album takes no posts any more")
                        break
                    batch = ids[start:start + SHARED_ALBUM_ADD_MAX]
                    taken: set[str] = set()

                    def take(asset_id: str, album_id: str = album_id, taken: set[str] = taken,
                             queued: dict[str, int] = queued) -> bool:
                        got = self.db.take_waiting_posts(album_id, [asset_id])
                        if got and not may_go_on():  # the app left or the session ended while it waited
                            self.db.wait_again(album_id, asset_id, queued[asset_id])
                            return False
                        taken.update(got)
                        return bool(got)  # else it waits no more (the library was removed)

                    rest = ids[start + SHARED_ALBUM_ADD_MAX:]
                    open_batch = (album_id, batch, taken, [], rest)
                    added, failed, closed, refusal = self._post_run(
                        album_id, batch, request_id=None, cancelled=cancelled, session=session, from_upload=True,
                        may_write=self._may_write_waiting, before_commit=take)
                    open_batch = (album_id, batch, taken, added, rest)
                    full = "album_full" in failed.values()
                    present = self.db.in_catalog(i for i, code in failed.items() if code == "not_addable")
                    # Taken, a photo waits no more: its post may be out. Else it waits if it surely wasn't.
                    later = set() if closed or full else {
                        i for i, code in failed.items() if i not in taken and (
                            code in ("not_sent", "cancelled")
                            or (code == "not_addable" and i not in present and queued[i] >= read_since_ms))}
                    told = {i: failed[i] for i in batch if i in failed and i not in later}
                    if not self._retired:  # signed out meanwhile: this catalog is someone else's now
                        if closed or full:  # and so is every photo after these
                            told |= {i: "not_sent" if closed else "album_full"
                                     for i in self.db.drop_waiting_posts(album_id) if i not in told}
                        else:  # those dropped before their post; a taken one's row now is a later upload's
                            self.db.take_waiting_posts(album_id, [i for i in batch if i not in taken and i not in later])
                        if later:
                            self._log(f"Shared Album post: {len(later)} photos wait to be posted later")
                    # The run ended early, or iCloud's answer was unclear: the next pass goes on.
                    stop = (refusal is not None or "not_confirmed" in failed.values()
                            or any(failed[i] in ("not_sent", "cancelled") for i in later))
                    last = stop or closed or full or not rest
                    # Those that go on waiting, and after the album's last answer, also those it didn't get to.
                    waiting = [i for i in batch if i in later] + (rest if last and not (closed or full) else [])
                    answer(album_id, added, told, "album_unavailable" if closed else "shared_album_add_failed",
                           waiting=waiting, last=last)
                    open_batch = None
                    unended = None if last else (album_id, rest)
                    if stop:
                        return
                    if closed or full:
                        break
                end_album()  # passed over: files dropped on it are still to be uploaded
        except Exception as exc:  # a photo taken off the list and not settled stays off: its post may be out
            self._log(f"Posting the waiting photos stopped: {type(exc).__name__}")
            if open_batch is not None:  # the app shows it posting until it hears the end
                album_id, batch, taken, added, rest = open_batch
                unended = None
                with contextlib.suppress(Exception):
                    self._emit({"event": "shared_album_added", "id": None, "album_id": album_id, "from_upload": True,
                                "ok": False, "code": "shared_album_add_failed", "added": added,
                                "failed": entries({i: "not_confirmed" for i in batch if i in taken and i not in added}),
                                "waiting": [i for i in batch if i not in taken] + rest, "last": True})
        finally:
            with contextlib.suppress(Exception):  # the pass ended in an album that the app was last told of
                end_album()
            with self._favorite_lock:
                self._shared_album_add = None
                owed, self._posts_owed = self._posts_owed, None
            try:
                if refusal is not None:
                    self._report_refused(session, refusal)
            finally:
                if owed is not None:
                    self._start_post_waiting(read_since_ms=owed)
                self._work_ended()

    def _start_shared_album_remove(self, msg: dict[str, Any]) -> None:
        album_id, ids = msg.get("album_id"), msg.get("asset_ids")
        reply = {"event": "shared_album_removed", "id": msg.get("id"), "album_id": album_id}
        code = ""
        if not self._removal_ok(album_id, ids):
            code = "invalid_request"
        elif not self.capabilities()["canSharedAlbums"]:
            code = "writes_unavailable"
        elif not self.db.has_shared_album(album_id):
            code = "album_unavailable"
        else:
            with self._favorite_lock:
                if self._shared_album_remove_busy or self._stop_event.is_set():
                    code = "write_busy"
                else:
                    self._shared_album_remove_busy = True
                    try:
                        self._shared_album_remove_thread = self._start_write(  # shutdown() waits for it
                            "chitra-shared-album-remove", self._write_shared_album_remove, reply,
                            list(dict.fromkeys(ids)))
                    except BaseException:
                        self._shared_album_remove_busy = False  # nothing was sent; goes back as command_failed
                        raise
        if code:
            self._emit({**reply, "ok": False, "code": code, "removed": [], "failed": []})

    def _write_shared_album_remove(self, reply: dict[str, Any], ids: list[str]) -> None:
        """Delete posts of a Shared Album, for everyone in it, then take them out of the catalog.

        Only those that the catalog says the user may delete are sent: iCloud's answer doesn't tell
        (``delete_assets``). Every post ends in ``removed`` or ``failed``. A request that iCloud
        clearly refused deleted nothing, and the next batch is still sent; the first one whose
        outcome is unclear ends the run, and the next sync reads the album to see what became of it.
        """
        album_id = reply["album_id"]
        removed: list[str] = []
        failed: dict[str, str] = {}
        gone = sent = False
        refusal: Exception | None = None
        session = self._current_session()  # before any request
        api = session[0]
        with self._state_lock:
            shared_lib = self._shared_stream_lib if self._api is api else None
        began = recording.clock()

        def usable() -> bool:
            return (self._api is api and self.capabilities()["canSharedAlbums"]
                    and not self._stop_event.is_set())

        try:
            mine = self.db.removable_posts(album_id, ids)
            failed = {i: "not_yours" for i in ids if i not in mine}
            wanted = [i for i in ids if i in mine]
            album = None
            if wanted and shared_lib is not None and usable():
                album = next((a for a in self._list_shared_albums(shared_lib) or [] if a.id == album_id), None)
                gone = album is None
            for start in range(0, len(wanted), DELETE_BATCH):
                if album is None or not usable():
                    break
                batch = wanted[start:start + DELETE_BATCH]
                sent = True
                try:
                    answers = delete_assets(album.service, album._album_location, album_id, batch)
                except SharedAlbumRefused as exc:
                    self._log(f"Shared Album remove: {exc}")
                    if exc.code == "busy":  # which doesn't say that nothing was deleted
                        break
                    failed.update(dict.fromkeys(batch, "refused"))
                    continue
                confirmed = [i for i in batch if answers.get(i)]
                if confirmed and not self._retired:  # signed out meanwhile: this catalog is someone else's now
                    with self._favorite_lock:  # see _upsert_rows()
                        self.db.remove_album_members("icloud_shared", album_id, confirmed)
                removed.extend(confirmed)
                failed.update({i: "refused" for i in batch if answers.get(i) is False})
                if len(answers) < len(batch):
                    self._log(f"Shared Album remove: iCloud's answer left {len(batch) - len(answers)} posts out")
                    break
        except Exception as exc:
            refusal = exc
            # Not its text, which can quote what iCloud answered.
            self._log(f"Shared Album remove: stopped by {type(exc).__name__}")
        finally:
            if (sent or gone or refusal is not None) and not self._retired:
                self._invalidate_shared_albums_freshness()
            if sent and len(removed) + sum(code == "not_yours" for code in failed.values()) < len(ids):
                try:
                    if not self._retired:
                        self.db.read_shared_album_again(album_id)
                except Exception as exc:  # still answer
                    self._log(f"Shared Album remove: could not have the album read again: {type(exc).__name__}")
            with self._favorite_lock:
                self._shared_album_remove_busy = False
            if gone:  # the next listing takes it out of the catalog
                self._emit({**reply, "ok": False, "code": "album_unavailable", "removed": [], "failed": []})
            else:
                self._answer_removal(reply, ids, removed, failed, began, session, refusal)

    def _album_to_post_to(self, shared_lib: Any, album_id: str) -> Any | None:
        """The Shared Album as iCloud has it now; None if it is gone or takes no posts any more."""
        return next((a for a in self._list_shared_albums(shared_lib) or [] if a.id == album_id and may_post(a)), None)

    def _post_each(self, album: Any, asset_ids: list[str], folder: Path, settle: Callable[[str, str], None],
                   usable: Callable[[], bool], cancelled: threading.Event,
                   may_write: Callable[[], bool] | None = None,
                   before_commit: Callable[[str], bool] | None = None) -> str:
        """Post each photo and wait until iCloud has processed it. ``settle(asset_id, code)`` hears
        what became of it, with no code once it is in the album. Returns the code of the photos it
        didn't settle, for which nothing was posted, or "album_unavailable" once iCloud says that the
        album is gone or takes none. Raises what ends the run otherwise, after settling the photo:
        as ``not_confirmed`` if its post may be out, or as ``not_sent`` if it failed before
        ``before_commit`` let the post go.
        """
        service, location = album.service, album._album_location
        batch_guid = new_guid()
        denied = False  # the last request asked about never left
        committed = False  # before_commit let the photo's post go out

        def unclear() -> str:
            # Without before_commit, a failure may be of the request that makes the post. With it, one
            # before it ran is of the upload URL or the bytes, which make no post: the photo waits.
            return "not_confirmed" if before_commit is None or committed else "not_sent"

        def commit(asset_id: str) -> bool:
            nonlocal committed
            committed = bool(before_commit(asset_id))  # type: ignore[misc]
            return committed

        def allowed() -> bool:
            nonlocal denied
            # Once the app has left, only if its work is to go on, whoever else keeps the server.
            denied = (cancelled.is_set() or not usable()
                      or not (may_write() if may_write else self._app_here or self._app_work_goes_on))
            return not denied

        for asset_id in asset_ids:
            if not allowed():
                break
            path = None
            committed = False
            try:
                path, filename, wait_s = self._file_to_post(asset_id, folder)
                if path is None:
                    if not allowed():  # which may be why there is none
                        break
                    settle(asset_id, "no_file")
                    continue
                try:
                    posted = post_file(service, location, album.id, path, filename=filename, batch_guid=batch_guid,
                                       asset_guid=new_guid(), authorize=allowed,
                                       before_commit=(lambda a=asset_id: commit(a)) if before_commit else None)
                except PostNotSent:
                    settle(asset_id, "not_sent")  # never sent: off the list for good, or back on it
                    continue
                except FileNotFoundError:  # someone emptied the cache's folder; nothing was posted yet
                    settle(asset_id, "no_file")
                    continue
                except SharedAlbumRefused as exc:
                    self._log(f"Shared Album post: {exc}")
                    if exc.code in ("unsupported", "refused"):
                        settle(asset_id, "refused")
                        continue
                    if exc.code == "album_full":
                        return "album_full"
                    if exc.code in ("not_allowed", "album_gone"):
                        return "album_unavailable"
                    settle(asset_id, unclear())  # busy, which doesn't say that nothing was posted
                    return "not_sent"
                except Exception:
                    if denied:
                        break
                    settle(asset_id, unclear())
                    raise
                try:  # also after a stop: the post is out
                    job = wait_for_jobs(service, location, [posted.job_id], timeout_s=wait_s, interval_s=SHARED_POST_POLL_S,
                                        sleep=self._stop_event.wait, authorize=usable)[posted.job_id]
                except Exception:
                    settle(asset_id, "not_confirmed")
                    raise
                if job.status == "ERROR":
                    self._log("Shared Album post: iCloud took a file but could not process it")
                settle(asset_id, {"COMPLETED": "", "ERROR": "refused"}.get(job.status, "not_confirmed"))
                if job.status not in ("COMPLETED", "ERROR", IN_PROGRESS):  # as unclear as no answer
                    return "not_sent"
            finally:
                if path is not None:
                    with contextlib.suppress(OSError):
                        path.unlink()
        return "cancelled" if cancelled.is_set() else "not_sent"

    def _file_to_post(self, asset_id: str, folder: Path) -> tuple[Path | None, str, float]:
        """Download what may be posted of a photo or video into ``folder``. Returns the file, the
        name to post it under, and how long iCloud may take to process it. No file if there is none
        to be had; a refused session raises, and so does a photo whose every lookup failed (#720): iCloud
        couldn't be asked, which says nothing about the photo, and the next photos would fail alike.

        Never one from the cache: that doesn't say which version of the photo it is.
        """
        info = self.db.lookup_asset_zone(asset_id, "icloud") or {}
        video = _normalize_item_type(info.get("item_type")) == "video"
        stem = Path(str(info.get("filename") or "")).stem or ("video" if video else "photo")
        wait_s = SHARED_POST_VIDEO_WAIT_S if video else SHARED_POST_WAIT_S
        tier = "original" if video else "display"  # which refuses a video, and reports no progress
        failures: list[Exception] = []
        for _ in range(2):
            try:
                # Asked anew: the photo may have been edited since the last lookup.
                found = self._lookup_live_asset(asset_id, force_refresh=True, wait_for_batch=False, tier=tier,
                                                strict=True)
            except Exception as exc:
                if _is_refusal(exc):
                    raise
                self._log(f"Shared Album post: lookup failed: {type(exc).__name__}")
                failures.append(exc)
                continue
            for url, ext in _files_to_post(found[1], video) if found else ():
                # Named as a partial file, which the app's start sweeps away after a crash.
                path = folder / f"{PARTIAL_PREFIX}post{ext}"
                try:
                    response = self._open_url_download(found[1], url)
                    if response is not None and self._downloader.stream_to_file(
                            response, target=path, asset_id=asset_id, tier=tier, gen=0):
                        return path, stem + ext, wait_s
                except Exception as exc:
                    if _is_refusal(exc):
                        raise
                    self._log(f"Shared Album post: download failed: {exc}")
        if len(failures) == 2:  # one that answered says that iCloud is there
            raise failures[-1]
        return None, "", wait_s

    @contextlib.contextmanager
    def _posting_folder(self) -> Iterator[Path]:
        """A folder for the files of one shared_album_add, gone with it. Only its own: after a
        sign-out, the run of the instance it retired may still be on its way out beside the next
        one. What a process that was cut short left, the start's sweep of partial files takes."""
        parent = self.cache_dir / POSTING_DIR
        parent.mkdir(mode=0o700, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=parent, ignore_cleanup_errors=True) as folder:
            yield Path(folder)

    def _show_posts(self, shared_lib: Any, album_id: str, stopping: Callable[[], bool]) -> None:
        """Read the album's members again, so that the catalog has the new posts. Stored without the
        album's ctag, so the next sync reads it once more, should iCloud's listing lag the posts."""
        album = next((a for a in self._list_shared_albums(shared_lib) or [] if a.id == album_id), None)
        if album is not None:
            self._read_shared_album(album, album_id, sync_tag="", stopping=stopping)

