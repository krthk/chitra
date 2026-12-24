"""Stands in for the image index worker in the search field's tests (CHITRA_INDEX_WORKER).

In the folder it is given: answers with answer.json ({"ids": [...], "weak": true} or {"code": "...",
"exit": n} or {"exit": n}), or, asked for people, with people.json (the answer itself, or a "code"
and "exit" as above), adds its arguments to asked.jsonl, and while the file "hold" exists doesn't
answer. Told to stop, it adds "stopped" to asked.jsonl."""
import json
from pathlib import Path
import signal
import sys
import time

folder, arguments = Path(sys.argv[1]), sys.argv[2:]


def note(entry) -> None:
    with open(folder / "asked.jsonl", "a") as log:
        log.write(json.dumps(entry) + "\n")


def stop(*_) -> None:
    note("stopped")
    sys.exit(130)


signal.signal(signal.SIGTERM, stop)
asks_people = arguments[0] == "people"
answer = json.loads((folder / ("people.json" if asks_people else "answer.json")).read_text())
note(arguments)
while (folder / "hold").exists():
    time.sleep(0.01)
if "code" in answer:
    print(json.dumps({"error": {"code": answer["code"], "message": "as the test asked"}}))
elif asks_people and "people" in answer:
    print(json.dumps(answer))
elif "ids" in answer:
    weak = {"person_weak": ["Anna"]} if answer.get("weak") else {}
    print(json.dumps([{"source": "icloud", "id": asset, "score": 1 - i / 1000, **weak} for i, asset in enumerate(answer["ids"])]))
sys.exit(answer.get("exit", 0))
