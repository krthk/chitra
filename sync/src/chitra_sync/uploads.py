"""Upload queue (F3.7, Q29): hands files from the UI to iCloud Photos, one at a time.

The queue lives in the catalog (``upload_queue``), so pending work survives restarts and
lost sessions. Files upload only while the sidecar may write (``canUpload``); otherwise
they wait. Nothing retries on a timer: the queue moves again when the UI adds or retries
files, signs in, or starts a sync. It also goes on after the app has closed, until it is empty
or has to wait. A file that fails for a reason a retry won't fix waits,
marked failed, until the user retries or discards it. Each file waits to start while
the user waits for downloads (the viewer, exports, thumbnails on screen), so uploads
never slow browsing.
"""

from __future__ import annotations

import os
import shutil
import stat
import tempfile
import threading
from pathlib import Path
from typing import TYPE_CHECKING, Any

import requests

from . import recording
from .db import PARTIAL_PREFIX, sharded_rel_path

if TYPE_CHECKING:
    from .server import Session, SyncServer

# What iCloud Photos takes from the web uploader. The live probe (#235) saw putAsset refuse
# valid GIF and TIFF files with 415, so neither is offered. DNG is still untested.
UPLOAD_EXTENSIONS = frozenset({
    ".jpg", ".jpeg", ".png", ".heic", ".heif", ".dng", ".webp",
    ".mov", ".mp4", ".m4v",
})
PERSONAL_ZONE = "PrimarySync"


class Uploader:
    """Runs the upload queue on its own thread, started on demand."""

    def __init__(self, server: SyncServer) -> None:
        self._s = server
        self._lock = threading.Lock()
        self._thread: threading.Thread | None = None
        self._again = False
        self.current: int | None = None
        self._began: dict[int, int] = {}  # upload_id -> when the worker began uploading it, for the recording

    # --- Commands ------------------------------------------------------------------------

    def queue(self, msg: dict[str, Any]) -> None:
        reply = {"event": "upload_queued", "id": msg.get("id")}
        files = _files(msg.get("files"))
        if files is None or type(msg.get("hold", False)) is not bool:
            self._s._emit({**reply, "ok": False, "code": "invalid_request"})
            return
        album_id, post_album_id = msg.get("album_id"), msg.get("post_album_id")
        if (any(a is not None and (not isinstance(a, str) or not a) for a in (album_id, post_album_id))
                or (album_id and post_album_id)):
            self._s._emit({**reply, "ok": False, "code": "invalid_request"})
            return
        caps = self._s.capabilities()
        if (not caps["canUpload"] or (album_id and not caps["canAlbums"])
                or (post_album_id and not caps["canSharedAlbums"])):
            self._s._emit({**reply, "ok": False, "code": "writes_unavailable"})
            return
        if ((album_id and not self._s.db.upload_album(album_id))
                or (post_album_id and not self._s.db.takes_posts(post_album_id))):
            # Shared albums, folders and smart albums can't take uploads, nor can a deleted album; a
            # Shared Album takes posts only if the last listing said so.
            self._s._emit({**reply, "ok": False, "code": "album_unavailable"})
            return
        rows = self._s.db.enqueue_uploads(files, hold=msg.get("hold", False), album_id=album_id,
                                          post_album_id=post_album_id)
        self._s._emit({**reply, "ok": True,
                       "uploads": [{"upload_id": r["upload_id"], "path": r["path"]} for r in rows]})
        self._catalog_changed(inserted=len(rows))
        self.kick()

    def release(self, msg: dict[str, Any]) -> None:
        """The Undo window closed: the held files may go."""
        for row in self._s.db.requeue_uploads(_ids(msg), from_state="held"):
            self._state(row, "queued")
        self.kick()

    def retry(self, msg: dict[str, Any]) -> None:
        for row in self._s.db.requeue_uploads(_ids(msg), from_state="failed"):
            self._state(row, "queued")
        self.kick()

    def discard(self, msg: dict[str, Any]) -> None:
        """Forget held, queued or failed files (Undo, Discard). The one uploading can't be called back."""
        # The worker takes its next file under the same lock, so a file is either discarded
        # or uploading, never reported discarded and then uploaded.
        with self._lock:
            gone = self._s.db.remove_uploads([i for i in _ids(msg) if i != self.current])
        for row in gone:
            self._state(row, "discarded")
        if gone:
            self._catalog_changed(deleted=len(gone))
            # A held or queued one kept its Shared Album's posts waiting: they may go now (#670).
            self._s._start_post_waiting()

    def announce(self) -> None:
        """Tell a (re)connected UI what is still waiting, so it can show it.

        A file still held belongs to an Undo window that closed with the last UI (a crash
        or a quit): the user never undid it, so it goes.
        """
        self._s.db.requeue_uploads(None, from_state="held")
        for row in self._s.db.pending_uploads():
            self._state(row, "uploading" if row["upload_id"] == self.current else row["state"],
                        row["error_code"])

    def kick(self) -> None:
        """Start the worker, or have the running one look again before it stops."""
        with self._lock:
            if self._thread is not None:
                self._again = True
                return
            self._thread = threading.Thread(target=self._run, daemon=True, name="chitra-upload")
            self._thread.start()

    def busy(self) -> bool:
        """Whether there may be a file to send now. Not once the queue waits, for a sign-in, say."""
        with self._lock:
            return self._thread is not None

    def join(self, timeout: float) -> None:
        with self._lock:  # kick() holds it until the thread it made has started
            thread = self._thread
        if thread is not None:
            thread.join(timeout=timeout)

    # --- Worker --------------------------------------------------------------------------

    def _run(self) -> None:
        while True:
            try:
                while not self._s._stop_event.is_set() and self._may_start():
                    if self._yield_to_browsing():
                        continue  # time passed: look at the session and the queue again
                    with self._lock:
                        row = self._s.db.next_queued_upload()
                        self.current = row["upload_id"] if row is not None else None
                    if row is None:
                        # Nothing left to send now: post what waits for that (#670).
                        self._s._start_post_waiting()
                        break
                    try:
                        if not self._upload_one(row):
                            # The uploads stop here: those done may still owe posts (#670). The pass checks
                            # whether it may post, and waits for an album's unfinished uploads itself.
                            self._s._start_post_waiting()
                            break
                    finally:
                        self.current = None
                        self._began.pop(row["upload_id"], None)
            except Exception as exc:  # never let the worker die holding the queue
                self._s._log(f"Upload queue stopped: {exc}")
            with self._lock:
                if not self._again or self._s._stop_event.is_set():
                    self._thread = None
                    break
                self._again = False
        self._s._work_ended()

    def _may_start(self) -> bool:
        """Whether another file may be sent. Not once the app has left and nothing is to go on
        without it: the file on its way still finishes, its album included, and the rest waits."""
        return (self._s._app_here or self._s._app_work_goes_on) and self._s.capabilities()["canUpload"]

    def _yield_to_browsing(self) -> bool:
        """Hold the next file while the user waits for photos to download (#243).

        An upload is one request per file and can't pause once sent, so the file uploading
        finishes; the next one starts when those downloads drain. The file stays queued and
        `current` stays unset meanwhile, so Discard still takes it. Returns True after waiting.
        """
        if not self._s._downloader.onscreen_fetches_pending() or self._s.db.next_queued_upload() is None:
            return False
        self._s._downloader.wait_for_onscreen_fetches()
        return True

    def _upload_one(self, row: dict[str, Any]) -> bool:
        """Upload one file. Returns False when the queue should wait for a later kick."""
        from .records import _asset_to_row

        path = Path(row["path"])
        try:
            sent = path.stat()
        except OSError:
            return self._fail(row, "file_missing")
        session = self._s._current_session()  # before any request, so a sign-in during this upload is noticed
        api = session[0]
        try:
            lib = self._personal_library()
        except Exception as exc:
            return self._interrupted(row, exc, session, otherwise="unavailable")
        client = getattr(lib, "_client", None)
        if lib is None or client is None:
            return self._wait(row, "unavailable")
        self._state(row, "uploading")
        if self._s._api is not api or not self._may_start():
            return self._wait(row, "")
        try:
            result = client.upload_file(str(path), zone_name=PERSONAL_ZONE)
        except OSError as exc:
            if isinstance(exc, requests.RequestException):
                return self._interrupted(row, exc, session)
            # Reading the file failed (moved, deleted, unreadable): this file's problem only.
            self._s._log(f"Upload: could not read the file: {exc}")
            return self._fail(row, "file_missing")
        except Exception as exc:
            return self._interrupted(row, exc, session)

        # A retry after an unclear outcome (a timeout after iCloud stored the file, a crash)
        # is safe: iCloud answers a file it already holds as a duplicate of that photo.
        duplicate = bool(getattr(result, "is_duplicate", False))
        asset_id = getattr(result, "cplAsset", None) or ""
        try:
            # Waits, bounded, until CloudKit has indexed the new records.
            asset = lib._hydrate_uploaded_asset(result)
        except Exception as exc:
            self._s._log(f"Uploaded, but could not read it back yet: {exc}")
            self._s._report_refused(session, exc)  # if that is why: no further file is sent under it
            asset = None
        seeded = None
        if asset is not None:
            catalog_row = _asset_to_row(asset, PERSONAL_ZONE)
            # pyicloud reads an upload back without these fields. The next sync's delta has them;
            # until then a duplicate keeps what its photo already has.
            catalog_row.details = None
            asset_id = catalog_row.asset_id
            if not duplicate and self._s._app_here:  # which keeps the cache under its limit
                # Before the photo is published, so opening it never starts a download.
                seeded = self._seed_cache(catalog_row, path, sent)
            # Through the server, so a favorite or delete confirmed meanwhile isn't undone.
            self._s._upsert_asset_batch([catalog_row])
        album_code = self._add_to_album(row, lib, asset_id if asset is not None else "", api, session)
        if row.get("post_album_id") and not asset_id:
            # iCloud named no photo, nor did the read-back find one: there is nothing to post (#670).
            album_code = "album_failed"
        if album_code and not self._s._app_here:
            # Nobody would hear of it. Kept as failed: a retry finds the photo in iCloud, and adds it.
            self._catalog_changed(inserted=int(asset is not None))
            self._fail(row, album_code)
        else:
            # With the post it waits for, if it was dropped on a Shared Album (#670). The photo is in
            # the catalog now, or a sync brings it. Announce upload_state before catalog_batch so the
            # UI rewrites focus/viewer/selection keys before starting the reload (#795).
            self._s.db.finish_upload(row["upload_id"], asset_id)
            self._state(row, "duplicate" if duplicate else "done", album_code, asset_id=asset_id)
            self._catalog_changed(inserted=int(asset is not None), deleted=1)
            if not self._s._app_here:
                self._remove_pasted(path)
        if seeded is not None:
            # Lets the UI keep the cache within its budget, as after any download.
            cache_key, rel_path = seeded
            self._s._emit({"event": "asset_ready", "source_id": "icloud", "asset_id": asset_id,
                           "tier": "original", "cache_key": cache_key, "rel_path": rel_path})
        if asset is None and self._s._api is api:
            # Without the records the placeholder would leave a gap until the next sync: ask for one.
            self._s._sync_after_upload()
        return True

    def _remove_pasted(self, path: Path) -> None:
        """An image pasted into Chitra only existed to be uploaded. The app removes it, if it is there."""
        pasted = os.path.realpath(self._s.db.db_path.with_name("pasted"))
        try:
            if os.path.realpath(path.parent) == pasted and stat.S_ISREG(path.lstat().st_mode):
                path.unlink()
        except OSError as exc:
            self._s._log(f"Upload: could not remove the pasted image: {exc.strerror}")

    def _add_to_album(self, row: dict[str, Any], lib: Any, asset_id: str, api: Any, session: Session) -> str:
        """Put the photo (new, or the one iCloud already had) in the upload's album.

        Returns "" or album_failed: the photo is in iCloud either way, so the upload is done.
        """
        from .writes import add_to_album

        album_id = row.get("album_id")
        if not album_id:
            return ""
        if self._s.db.deleted_here(album_id):  # deleted after the file was queued: the photo is uploaded
            return ""
        if not asset_id:  # not read back: the photo is in iCloud, but not known well enough to add
            return "album_failed"
        try:
            add_to_album(lib, asset_id, album_id, authorize=lambda: self._s._api is api
                         and self._s.capabilities()["canAlbums"] and not self._s._stop_event.is_set()
                         and not self._s.db.deleted_here(album_id),  # also between tries
                         on_busy=lambda code: self._s._log(f"Upload: iCloud was busy ({code}); adding to the "
                                                           "album again shortly"))
        except Exception as exc:
            self._s._report_refused(session, exc)  # if that is why: no further file is sent under it
            if self._s.db.deleted_here(album_id):  # deleted meanwhile: the photo is uploaded, and that is all
                self._s._log(f"Upload: the album was deleted while the photo went into it: {exc}")
                return ""
            self._s._log(f"Upload: could not add to the album: {exc}")
            return "album_failed"
        self._s.db.add_album_member(album_id, asset_id)
        if self._s.db.refresh_album_summaries("icloud", [album_id])[0] > 0:
            self._s._emit({"event": "albums_updated"})
        return ""

    def _interrupted(self, row: dict[str, Any], exc: Exception, session: Session, *,
                     otherwise: str | None = None) -> bool:
        """A request failed: wait for sign-in or the network, or (otherwise=None) fail the file."""
        from .reading import _is_auth_error, _is_refusal, _is_transient_error

        if isinstance(exc, (requests.ConnectionError, requests.Timeout)) and not _is_auth_error(exc):
            return self._wait(row, "network")
        if _is_refusal(exc):
            # Queued again either way. Under a replaced session the sign-in that replaced it
            # kicks the queue, which then uploads under the newer session.
            self._wait(row, "")
            self._s._report_refused(session, exc)
            return False
        if _is_transient_error(exc):
            return self._wait(row, "network")
        if otherwise is not None:
            self._s._log(f"Upload: iCloud library unavailable: {exc}")
            return self._wait(row, otherwise)
        self._s._log(f"Upload failed: {exc}")
        return self._fail(row, "upload_failed")

    def _personal_library(self) -> Any | None:
        libs = self._s._ensure_libraries()
        return next((lib for lib in libs.values()
                     if (getattr(lib, "zone_id", None) or {}).get("zoneName") == PERSONAL_ZONE), None)

    def _seed_cache(self, catalog_row: Any, path: Path, sent: os.stat_result) -> tuple[str, str] | None:
        """Keep the bytes just uploaded as the cached original, so nothing downloads again.

        Videos too: playback and export both find an original. A file changed since it was
        sent is left out, since its bytes would no longer match the photo in iCloud.
        """
        from .records import _cache_plan_for_info

        info = {"source_id": "icloud", "filename": catalog_row.filename, "item_type": catalog_row.item_type,
                "original_checksum": catalog_row.original_checksum}
        cache_key, ext, _ = _cache_plan_for_info(catalog_row.asset_id, "original", info)
        rel_path = sharded_rel_path("original", cache_key, ext)
        target = self._s.cache_dir / rel_path
        tmp: str | None = None
        def unchanged() -> bool:
            now = path.stat()
            return (now.st_size, now.st_mtime_ns, now.st_ino) == (sent.st_size, sent.st_mtime_ns, sent.st_ino)

        try:
            if not unchanged():
                return None
            target.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
            # If this is interrupted, the app's next start sweeps it away.
            fd, tmp = tempfile.mkstemp(prefix=PARTIAL_PREFIX, dir=str(target.parent))
            os.close(fd)
            shutil.copyfile(path, tmp)
            # Edited during the copy, or signed out meanwhile (the cache is someone else's now).
            if not unchanged() or self._s._retired:
                return None
            os.replace(tmp, target)
            tmp = None
            try:
                self._s.db.record_cache_entry(cache_key, "original", rel_path, target.stat().st_size)
            except Exception:
                target.unlink(missing_ok=True)
                raise
        except Exception as exc:
            self._s._log(f"Upload: could not keep a cached copy: {exc}")
            return None
        finally:
            if tmp is not None:
                Path(tmp).unlink(missing_ok=True)
        return cache_key, rel_path

    def _catalog_changed(self, *, inserted: int = 0, deleted: int = 0) -> None:
        self._s._note_catalog_change(inserted, 0, deleted)
        self._s._flush_catalog_batch()

    def _wait(self, row: dict[str, Any], code: str) -> bool:
        self._settle()
        self._state(row, "queued", code)
        return False

    def _fail(self, row: dict[str, Any], code: str) -> bool:
        self._s.db.set_upload_state(row["upload_id"], "failed", code)
        self._settle()
        self._state(row, "failed", code)
        return True

    def _settle(self) -> None:
        """The file is no longer uploading: a Discard answering the state about to be sent must work."""
        with self._lock:
            self.current = None

    def _state(self, row: dict[str, Any], state: str, code: str = "", *, asset_id: str = "") -> None:
        event = {"event": "upload_state", "upload_id": row["upload_id"], "path": row["path"], "state": state}
        if code:
            event["code"] = code
        if asset_id:
            event["asset_id"] = asset_id
        if threading.current_thread() is self._thread:  # the worker's own: not a replay to a UI, nor a Discard
            self._record(row["upload_id"], state, code)
        self._s._emit(event)

    def _record(self, upload_id: int, state: str, code: str) -> None:
        """Time each upload from when the worker begins it to its end, or to a wait for the network
        or a sign-in; one queued again without a reason isn't recorded."""
        if state == "uploading":
            if began := recording.clock():
                self._began[upload_id] = began
            return
        began = self._began.pop(upload_id, 0)
        if began and (state != "queued" or code):
            done = state in ("done", "duplicate")
            recording.timed("icloud_write", began, kind="upload", n=1, done=int(done), failed=int(not done),
                            outcome=state, error=code or None)


VIDEO_EXTENSIONS = frozenset({".mov", ".mp4", ".m4v"})
# What each optional number may be: beyond these, dates and SQLite can't take it.
_INT_RANGES = {"capture_ms": (-10**13, 10**13), "tz_offset_sec": (-18 * 3600, 18 * 3600),
               "width": (0, 2**31 - 1), "height": (0, 2**31 - 1)}


def _files(raw: Any) -> list[dict[str, Any]] | None:
    """The files of an `upload` command, or None if any is unusable (then nothing is queued)."""
    if not isinstance(raw, list) or not raw:
        return None
    files = []
    for f in raw:
        if not isinstance(f, dict) or not isinstance(f.get("path"), str) or not _uploadable(f["path"]):
            return None
        if any(k in f and (type(f[k]) is not int or not lo <= f[k] <= hi) for k, (lo, hi) in _INT_RANGES.items()):
            return None
        files.append({**{k: f[k] for k in _INT_RANGES if k in f}, "path": f["path"],
                      "video": Path(f["path"]).suffix.lower() in VIDEO_EXTENSIONS})
    return files


def _uploadable(path: str) -> bool:
    p = Path(path)
    return p.is_absolute() and p.suffix.lower() in UPLOAD_EXTENSIONS and p.is_file()


def _ids(msg: dict[str, Any]) -> list[int]:
    ids = msg.get("upload_ids")
    return [i for i in ids if type(i) is int and 0 < i < 2**63] if isinstance(ids, list) else []
