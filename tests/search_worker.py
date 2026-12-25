"""Stands in for the image index worker in the search field's tests (CHITRA_INDEX_WORKER).

In the folder it is given: answers with answer.json ({"ids": [...], "scores": [...], "silent": true: no vector} or {"code": "...",
"exit": n} or {"exit": n}; asked for a description's vector, always with the same one, the index holding
the photos: search_worker.h), or, asked for its status, with status.json or, told to build (as the worker,
or as `chitra index`), with the lines in build.json (each from a list: with its first, until the last), and waits while "hold-build" exists; adds its arguments to asked.jsonl, and while the file "hold" exists doesn't
answer. Told to stop, it adds "stopped" to asked.jsonl, and ends as if it were done while "finishes-on-stop" exists."""
from base64 import b64encode
import json
import os
from pathlib import Path
import signal
import struct
import sys
import time

folder, arguments = Path(sys.argv[1]), sys.argv[2:]


def note(entry) -> None:
    with open(folder / "asked.jsonl", "a") as log:
        log.write(json.dumps(entry) + "\n")


def stop(*_) -> None:
    note("stopping")
    while (folder / "hold-stop").exists():
        time.sleep(0.01)
    note("stopped")
    sys.exit(0 if (folder / "finishes-on-stop").exists() else 130)


signal.signal(signal.SIGTERM, stop)
builds = arguments[0] in ("build", "index")
name = {"status": "status", "build": "build", "index": "build"}.get(arguments[0], "answer")
answer = json.loads((folder / f"{name}.json").read_text())
if isinstance(answer, list):
    if len(answer) > 1:
        (folder / f"{name}.json").write_text(json.dumps(answer[1:]))
    answer = answer[0]
note(arguments)
if builds:
    (folder / "build-pid").write_text(str(os.getpid()))
    for line in answer["lines"]:
        print(json.dumps(line), flush=True)
    while (folder / "hold-build").exists():
        time.sleep(0.01)
    sys.exit(answer.get("exit", 0))
while (folder / "hold").exists():
    time.sleep(0.01)
if "code" in answer:
    print(json.dumps({"error": {"code": answer["code"], "message": "as the test asked"}}))
elif name == "status":
    print(json.dumps(answer))
elif arguments[0] == "embed" and answer.get("silent"):
    pass
elif arguments[0] == "embed" and "ids" in answer:
    print(json.dumps({"model": "fake", "revision": "1", "vector": b64encode(struct.pack("<4e", 1, 0, 0, 0)).decode()}))
sys.exit(answer.get("exit", 0))
