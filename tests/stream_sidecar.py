#!/usr/bin/env python3
"""Synthetic sidecar for actual Qt range playback; gates are controlled by the UI test."""
import argparse
import json
from pathlib import Path
import sys
import threading

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "sync/src"))
from chitra_sync.videostream import VideoStream

parser = argparse.ArgumentParser()
for name in ("clip", "counter", "start", "finish"):
    parser.add_argument("--" + name, type=Path, required=True)
args, _ = parser.parse_known_args()
stream = None


def emit(event):
    print(json.dumps(event), flush=True)


class Response:
    status_code = 206

    def __init__(self, requested):
        left, right = requested[6:].split("-")
        total = args.clip.stat().st_size
        self.start = int(left) if left else max(0, total - int(right))
        self.end = min(total - 1, int(right)) if left and right else total - 1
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
        stream = VideoStream(Response, lambda reason: None)
        emit({"event": "video_stream_ready", "asset_id": message["asset_id"],
              "request_id": message["request_id"], "url": stream.url})
    elif command == "close_video":
        if stream:
            stream.close()
            stream = None
    elif command == "shutdown":
        if stream:
            stream.close()
        break
