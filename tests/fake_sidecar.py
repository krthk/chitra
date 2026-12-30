"""What the stand-in chitra-sync scripts of the C++ tests share (fakeSidecar() in standin.h). A script
says only what its test needs beyond a signed-in sidecar that greets, resumes and shuts down:

    def fetch(msg):
        for asset in msg["asset_ids"]: ready(asset, msg["tier"], b"...")
    serve(fetch_assets=fetch)
"""

import json
from pathlib import Path
import sys
import threading

args = sys.argv[1:]
here = Path(sys.argv[0]).parent
cache = Path(args[args.index("--cache-dir") + 1]) if "--cache-dir" in args else here
_lock = threading.Lock()


def emit(event, **fields):
    with _lock:
        print(json.dumps({"event": event, **fields}), flush=True)


def auth(state="authenticated", apple_id="test@example.com", **fields):
    emit("auth_state", state=state, apple_id=apple_id, hint=fields.pop("hint", ""), **fields)


def ready(asset, tier, data, source="icloud", suffix=".png"):
    """Stores data as the asset's file of that tier, and says that it is there."""
    path = cache / tier / f"{asset}{suffix}"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    emit("asset_ready", source_id=source, asset_id=asset, tier=tier, cache_key=f"{source}|{asset}",
         rel_path=str(path.relative_to(cache)))


def serve(state="authenticated", log=None, hello=None, **handlers):
    """Answers commands until shutdown. A handler named after a command replaces its answer here.
    log: a file in the script's folder that gets every command as a line of JSON. hello: fields to
    add to the greeting."""
    for line in sys.stdin:
        msg = json.loads(line)
        cmd = msg.get("cmd")
        if log:
            with (here / log).open("a") as out:
                out.write(json.dumps(msg) + "\n")
        if cmd in handlers:
            handlers[cmd](msg)
        elif cmd == "hello":
            emit("hello", id=msg.get("id"), ok=True, **(hello or {}))
        elif cmd == "auth_resume" and state:
            auth(state)
        if cmd == "shutdown":
            break
