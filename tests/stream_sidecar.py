#!/usr/bin/env python3
"""Synthetic sidecar for actual Qt range playback; gates are controlled by the UI test."""
import argparse
import json
from pathlib import Path
import sys
import threading

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "sync/src"))
from chitra_sync.videostream import PlayableDownload, VideoStream

parser = argparse.ArgumentParser()
for name in ("clip", "counter", "start", "finish", "cache-dir"):
    parser.add_argument("--" + name, type=Path, required=True)
args, _ = parser.parse_known_args()
stream = None
opens = 0
emit_lock = threading.Lock()


def emit(event):
    with emit_lock:
        print(json.dumps(event), flush=True)


def mark(synced):
    """A later event on the same pipe: the app handles events in order, so the test waits for
    this one (via syncSynced) to know everything sent before it has been handled."""
    emit({"event": "sync_progress", "phase": "idle", "synced": synced, "total": synced})


def complete(asset_id):
    emit({"event": "asset_ready", "asset_id": asset_id, "tier": "video", "rel_path": "videos/stream.mp4"})
    mark(MARK_COMPLETE)


MARK_CLOSED = 50    # after close_video has been handled (the stream and its temp file are gone)
MARK_COMPLETE = 77  # after asset_ready
MARK_OPENS = 100    # after sync_start: 100 + the number of open_video commands received


class Response:
    def __init__(self, requested):
        left, right = requested[6:].split("-")
        total = args.clip.stat().st_size
        self.start = int(left) if left else max(0, total - int(right))
        self.end = min(total - 1, int(right)) if left and right else total - 1
        # Like Apple's CDN: "bytes=0-" is answered 200 with the whole file.
        self.status_code = 200 if requested == "bytes=0-" else 206
        self.headers = {"Content-Range": f"bytes {self.start}-{self.end}/{total}",
                        "Content-Length": str(self.end - self.start + 1), "Content-Type": "video/mp4"}
        self.stopped = threading.Event()

    def iter_content(self, _size):
        with args.clip.open("rb") as file:
            file.seek(self.start)
            position = self.start
            while position <= self.end and not self.stopped.is_set():
                gate = args.start if position < 256 * 1024 else args.finish
                while not gate.exists() and not self.stopped.wait(0.02):
                    pass
                if self.stopped.is_set():
                    return
                chunk = file.read(min(32768, self.end - position + 1))
                if not chunk:
                    return
                with args.counter.open("a") as counter:
                    counter.write(str(len(chunk)) + "\n")
                position += len(chunk)
                yield chunk

    def close(self):
        self.stopped.set()


for line in sys.stdin:
    message = json.loads(line)
    command = message.get("cmd")
    if command == "hello":
        emit({"event": "hello", "video_streaming": True})
    elif command == "auth_resume":
        emit({"event": "auth_state", "state": "authenticated"})
    elif command == "open_video":
        if stream:
            stream.close()
        opens += 1
        asset_id = message["asset_id"]
        download = PlayableDownload(
            Response, args.cache_dir / "videos" / "stream.mp4",
            lambda size, asset_id=asset_id: complete(asset_id),
            lambda reason: None)
        stream = VideoStream(download)
        emit({"event": "video_stream_ready", "asset_id": message["asset_id"],
              "request_id": message["request_id"], "url": stream.url})
    elif command == "close_video":
        if stream:
            stream.close()
            stream = None
            # close() returns at once; the test reads the cache folder after this marker.
            if not download.retired.wait(30):
                raise SystemExit("the closed download never finished cleaning up")
        mark(MARK_CLOSED)
    elif command == "sync_start":
        mark(MARK_OPENS + opens)
    elif command == "shutdown":
        if stream:
            stream.close()
        break
