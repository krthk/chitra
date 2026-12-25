"""Makes the library that tests/search_answers.json is about: `python3 search_library.py FOLDER` writes
FOLDER/data and FOLDER/cache, with an image index built by the worker and the stand-in models of
index_worker.py. The answers are what the worker itself said of it, before the app read the index (#560)."""
import contextlib
import io
from pathlib import Path
import random
import sqlite3
import sys

from index_worker import FakeFaces, FakeModel, FakeOcr, Library, chitra_index

WORDS = ["Green", "market", "green-market", "\u00c9t\u00e9", "total", "30.66", "\u5408\u8a08", "\u00bd", "a_b", "caf\u00e9s", "\x1fodd\u00a0space"]
NO_FACE = b"1 1 1 1"


def crop(face: str) -> bytes:
    return f"1 1 1 1\nface {face}".encode()


def make(root: Path) -> Library:
    library, choice = Library(root), random.Random(560)
    library.sql("INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud')")
    library.add_person("ana", "Ana D\u00edaz", crop("9 0 0 1"), crop("8 2 0 0"))
    library.add_person("bea", "Bea", crop("8 4 0 0"))  # like Ana
    library.add_person("bo", "Bo", crop("0 9 0 0"), None)
    library.add_person("bo2", "bo", crop("0 0 9 1"))  # another of that name
    library.add_person("bob", "Bob", crop("0 1 9 9"), merged_into="bo")
    library.add_person("cat", "Bo", crop("0 5 5 0"))  # a pet of that name
    library.add_person("toto", "Toto", crop("9 0 0 1"))
    library.sql("UPDATE people SET detection_type = 3 WHERE person_id IN ('cat', 'toto')")
    library.add_person("cy", "Cy", None)  # not downloaded
    library.add_person("di", "Di", NO_FACE, b"damaged")
    library.add_person("eve", "Eve \u017bak", crop("-9 0 0 0"))
    library.add_person("nobody", "", crop("9 1 0 0"))
    toward = ["9 0 0 1", "8 2 0 0", "8 4 0 0", "0 9 0 0", "0 0 9 1", "0 1 9 9"]
    for i in range(60):
        numbers = [choice.randint(-9, 9) for _ in range(4)] if i % 4 else [3, 1, 0, 0]  # some are the same picture
        lines = [" ".join(map(str, numbers)) if any(numbers) else "1 0 0 0"]
        lines += [" ".join(choice.choices(WORDS, k=4)) for _ in range(2)]
        for _ in range(choice.choice([0, 1, 1, 2, 3])):
            near = [int(n) * 3 + choice.randint(-7, 7) for n in choice.choice(toward).split()]
            lines.append("face " + (choice.choice(toward) if choice.random() < 0.3 else " ".join(map(str, near))))
        if i in (17, 18):  # the only ones like Eve, and not much
            lines[3:] = ["face -5 0 0 -9"]
        library.add(f"r{i:02}", None if i == 39 else "\n".join(lines).encode(), media_kinds=1 if i % 20 == 5 else 1 << 7,
                    local_day=20240101 + i % 28, capture_epoch_ms=choice.randint(1, 10 ** 12),
                    zone_name="SharedSync-1" if i % 3 == 0 else "PrimarySync")
    with contextlib.redirect_stdout(io.StringIO()) as said:
        if chitra_index.main(["build", "--json-progress", "--cpu", *library.args], FakeModel(), FakeOcr(), FakeFaces()) != 0:
            sys.exit(said.getvalue())
    # The answers are from before a reference picture had a date, which can make a face someone else's (#679).
    with contextlib.closing(sqlite3.connect(library.data / "index.db")) as index, index:
        index.execute("UPDATE crop_dates SET capture_ms = NULL")
    # Since the build: some hidden, one deleted, some edited, one new, and a reference picture gone from the cache.
    library.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id IN ('r01', 'r10')")
    library.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'r44'")
    library.sql("UPDATE masters SET thumb_checksum = 'edited-' || master_id WHERE master_id IN ('m-r50', 'm-r51')")
    library.add("new", NO_FACE, media_kinds=1 << 7, local_day=20240115)
    (library.cache / chitra_index.crop_file(library.cache, "bea-0").path).unlink()
    return library


if __name__ == "__main__":
    make(Path(sys.argv[1]))
