"""Stands in for the image index worker in the search field's tests (CHITRA_INDEX_WORKER).

In the folder it is given: answers with answer.json ({"ids": [...], "scores": [...], "silent": true: no vector} or {"code": "...",
"exit": n} or {"exit": n}; asked for a description's vector, always with the same one, the index holding
the photos: search_worker.h), through the worker's own serve(), as "embed --serve" does. There "garbled": true
prints something else, "vector": V gives that one, "hang": TEXT never answers that one, "die": true ends it without an answer, helper-pids gets its process id, asked.jsonl has
["describe", TEXT] for each one, "answered" when that is answered, and "idle" in the folder is how many seconds it waits. As "check
--serve" it does all the same, with ["check", TEXT, PHOTO...] for each one, and gives each photo the p that "likely" ({PHOTO: p})
has for it ("TEXT PHOTO" for one question alone), else null, or "p": [...] as it is; check.json, if there, is its answer.json, and
it also waits while "hold-check" exists. "early": true there has either fail as it starts, before any question, and
while "hold-start" exists neither gets that far. Or, asked for its status, with status.json or, told to build (as the worker,
or as `chitra index`), with the lines in build.json (each from a list: with its first, until the last), and waits while "hold-build" exists, with the file "held-build" there once it does; adds its arguments to asked.jsonl, and while the file "hold" exists doesn't
answer. "reader status" answers with reader-status.json, not ready without the model's ready.json, and "reader get" prints the lines of reader-get.json as a build does, holding
reader.lock in the data folder and writing into the model's folder all the time while "hold-reader" exists, and nothing of that while "hold-reader-start" does; once it has ended well,
reader-status.json says ready, or what "then" has. reader-pids gets its process id, and reader-status-pids that of the other, which no SIGTERM ends. Told to stop, it adds "stopped" to asked.jsonl, and ends as if it were done while "finishes-on-stop" exists."""
from base64 import b64encode
import fcntl
import json
import os
from pathlib import Path
import shutil
import signal
import struct
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "share/index"))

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


def held() -> None:
    while (folder / "hold").exists():
        time.sleep(0.01)


def describe(request: dict) -> dict:
    answer = misbehave(["describe", request["text"]])
    if "vector" in answer:
        return {"model": "fake", "revision": "1", "vector": answer["vector"]}
    return {} if answer.get("silent") else {
        "model": "fake", "revision": "1", "vector": b64encode(struct.pack("<4e", 1, 0, 0, 0)).decode()}


def check(request: dict) -> dict:
    text, photos = request["text"], request["photos"]
    answer = misbehave(["check", text, *photos])
    likely = answer.get("likely", {})
    return {"p": answer.get("p", [likely.get(f"{text} {photo}", likely.get(photo)) for photo in photos])}


def load():
    while (folder / "hold-start").exists():
        time.sleep(0.01)
    kind, answers = ("describe", describe) if arguments[0] == "embed" else ("check", check)
    if (answer := answer_for(kind)).get("early"):
        fail(answer)
    return answers


def answer_for(kind: str) -> dict:
    own = folder / f"{kind}.json"
    return json.loads(file.read_text()) if (file := own if own.exists() else folder / "answer.json").exists() else {}


def fail(answer: dict) -> None:
    """As the answer says, which may end this."""
    if "code" in answer:
        print(json.dumps({"error": {"code": answer["code"], "message": "as the test asked"}}), flush=True)
    if answer.get("garbled"):
        print("Traceback (most recent call last):", flush=True)
    if answer.get("die") or "exit" in answer:
        os._exit(answer.get("exit", 0))


def misbehave(asked: list[str]) -> dict:
    """Notes the question and does what answer.json says is wrong, which may end this. Returns that file's answer."""
    kind, text = asked[:2]
    note(asked)
    held()
    while kind == "check" and (folder / "hold-check").exists():
        time.sleep(0.01)
    answer = answer_for(kind)
    while answer.get("hang") == text:
        time.sleep(1)
    fail(answer)
    note("answered")
    return answer


def model_folder(arguments: list[str]) -> Path:
    return Path(arguments[arguments.index("--data-dir") + 1]) / "models/qwen3-vl-reranker-2b/revision"


def get_reader(model: Path) -> int:
    answer = json.loads((folder / "reader-get.json").read_text())
    with open(folder / "reader-pids", "a") as pids:
        pids.write(f"{os.getpid()}\n")
    while (folder / "hold-reader-start").exists():
        time.sleep(0.01)
    lock = open(model.parents[2] / "reader.lock", "w")
    fcntl.flock(lock, fcntl.LOCK_EX)
    model.mkdir(parents=True, exist_ok=True)
    (model / "model.safetensors.part").write_text("some")
    for line in answer["lines"]:
        print(json.dumps(line), flush=True)
    written = 0
    while (folder / "hold-reader").exists():
        (model / "making" / str(written)).mkdir(parents=True, exist_ok=True)
        written += 1
        time.sleep(0.001)
    if "then" in answer:
        (folder / "reader-status.json").write_text(json.dumps(answer["then"]))
    if answer.get("exit", 0) == 0:
        shutil.rmtree(model)
        model.mkdir()
        (model / "ready.json").write_text("{}")
        (folder / "reader-status.json").write_text(json.dumps({"usable": True, "ready": True, "missing_bytes": 0, "runtime_downloaded": True}))
    return answer.get("exit", 0)


signal.signal(signal.SIGTERM, stop)
if arguments[:2] == ["reader", "get"]:
    note(arguments[:2])
    sys.exit(get_reader(model_folder(arguments)))
if arguments[0] == "reader":
    signal.signal(signal.SIGTERM, signal.SIG_IGN)  # as in a driver that hangs
    with open(folder / "reader-status-pids", "a") as pids:
        pids.write(f"{os.getpid()}\n")
    note(arguments[:2])
    held()
    answer = json.loads((folder / "reader-status.json").read_text())
    if answer.get("ready") and not (model_folder(arguments) / "ready.json").exists():
        answer.update(ready=False, missing_bytes=4266562966)
    print(json.dumps(answer))
    sys.exit(answer.get("exit", 0))
if arguments[0] in ("embed", "check"):
    from chitra_index import SERVE_IDLE_SECONDS, serve

    with open(folder / "helper-pids", "a") as pids:
        pids.write(f"{os.getpid()}\n")
    idle = folder / "idle"
    serve(load, float(idle.read_text()) if idle.exists() else SERVE_IDLE_SECONDS)
    sys.exit()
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
        (folder / "held-build").touch()
        time.sleep(0.01)
    sys.exit(answer.get("exit", 0))
held()
if "code" in answer:
    print(json.dumps({"error": {"code": answer["code"], "message": "as the test asked"}}))
elif name == "status":
    print(json.dumps(answer))
sys.exit(answer.get("exit", 0))
