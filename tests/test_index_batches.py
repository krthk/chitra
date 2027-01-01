"""Builds of some photos (`build --photo`, #822) against builds of all, with the stand-in models.

`chitra index --fetch` runs the worker once for each batch of larger images it fetched, naming those photos, and the
worker reads only them. A mistake there would remove, change or leave the index rows of photos wrongly, or count wrong.
These tests take seeded random libraries through random changes (photos added, edited, hidden, deleted, expunged,
restored, re-dated, screenshots, images downloaded at every size or evicted, damaged ones, faces added and removed,
people with a name), then build the same state twice: once whole, and once in batches of named photos, in random order
and partitions, some stopped halfway and run again. Every row of the index and every count of the `done` events must
come out the same, and each batch must leave every row of a photo it doesn't name exactly as it was.
tests/test_index.py has the cases one at a time."""
import contextlib
import io
import json
from pathlib import Path
import random
import shutil
import sqlite3
import unittest
from unittest import mock

from index_worker import FakeFaceReader, FakeImages, FakeReader, Library, WorkerTest, chitra_index

VECTORS = ("1 0 0 0", "0 1 0 0", "0 0 1 0", "0 0 0 1", "0 0 0 1", "1 1 0 0", "0 1 1 0", "1 0 0 1")
TEXTS = ("words", "receipt total", "boarding pass", "damaged")  # the stand-in reader fails on "damaged"
FACES = ("1 0 0 0", "0 1 0 0", "0 0 1 0", "1 1 0 0")
# The counts of a `done` event that say what the build did, and those that say what is left of the photos it read.
WORK = ("indexed", "sharpened", "failed", "removed", "skipped_no_image", "pending", "text.read", "text.failed",
        "faces.read", "faces.failed", "faces.found")
LEFT = ("text.skipped", "text.waiting", "text.others", "text.needs_larger", "text.no_image", "text.thumbnail_only", "faces.waiting",
        "faces.needs_larger", "needs_thumbnail")


def field(done: dict, path: str):
    stage, _, key = path.rpartition(".")
    return (done[stage] if stage else done)[key]


class RandomLibrary:
    """A synthetic library that changes at random, the way syncs and downloads change it."""

    def __init__(self, library: Library, rng: random.Random):
        self.library, self.rng, self.names, self.versions = library, rng, [], 0

    def sql(self, statement: str, *values) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.library.catalog)) as db, db:
            return db.execute(statement, values).fetchall()

    def picture(self) -> bytes:
        rng = self.rng
        if rng.random() < 0.06:
            return b"not a picture"
        lines = [rng.choice(VECTORS)]
        if rng.random() < 0.5:
            lines.append(rng.choice(TEXTS))
        lines += [f"face {rng.choice(FACES)}" for _ in range(rng.choice((0, 0, 1, 2)))]
        return "\n".join(lines).encode()

    def put(self, key: str, tier: str, image: bytes | None = None, suffix: str = ".jpg") -> None:
        """Caches an image under this key, in place of the one there was: another download, at another size."""
        self.evict(key, tier)
        self.versions += 1
        rel = f"{tier}s/{chitra_index.key_hash(key)}-{self.versions}{suffix}"
        (self.library.cache / rel).parent.mkdir(exist_ok=True)
        (self.library.cache / rel).write_bytes(self.picture() if image is None else image)
        self.sql("INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES (?, ?, ?)", key, tier, rel)

    def evict(self, key: str, tier: str) -> None:
        for rel, in self.sql("DELETE FROM cache_entries WHERE cache_key = ? AND tier = ? RETURNING rel_path", key, tier):
            (self.library.cache / rel).unlink()

    def keys(self, name: str) -> dict[str, list[str]]:
        """The keys each tier of this photo may be cached under now (CacheManager::lookupKeys)."""
        [(thumb, original, edited, adjusted)] = self.sql(
            "SELECT m.thumb_checksum, m.original_checksum, a.edited_checksum, a.has_adjustments FROM masters m "
            "LEFT JOIN assets a ON a.master_id = m.master_id WHERE m.master_id = ?", f"m-{name}")
        own = f"icloud|{name}"
        return {"thumb": [thumb or own, own], "preview": [thumb or own], "display": [*filter(None, [edited]), own],
                "original": [] if adjusted else [*filter(None, [original]), own]}

    def small_image(self, name: str) -> bool:
        keys = self.keys(name)
        return any(self.sql("SELECT 1 FROM cache_entries WHERE cache_key = ? AND tier = ?", key, tier)
                   for tier in ("thumb", "preview") for key in keys[tier])

    def screenshot(self, name: str) -> bool:
        return bool(self.sql("SELECT 1 FROM assets WHERE asset_id = ? AND media_kinds & ?", name, chitra_index.SCREENSHOT))

    def add(self) -> None:
        rng, name = self.rng, f"p{len(self.names)}"
        self.names.append(name)
        kinds = rng.choice([0] * 8 + [chitra_index.VIDEO, chitra_index.SCREENSHOT])
        self.library.add(name, None, checksum=rng.choice([f"{name}-k0", f"{name}-k0", ""]), media_kinds=kinds,
                         capture_epoch_ms=rng.randrange(5))
        self.sql("UPDATE masters SET original_checksum = ? WHERE master_id = ?", rng.choice(["", f"{name}-o0"]), f"m-{name}")
        for tier, chance in (("thumb", 0.45), ("preview", 0.5), ("display", 0.25), ("original", 0.15)):
            if rng.random() < chance:
                self.download(name, tier)
        self.keep_screenshots_seen(name)

    def keep_screenshots_seen(self, name: str) -> None:
        """A screenshot always has a thumbnail or preview here. A build of some photos chooses those to read the text of
        among the ones it embeds, as it did before #822; a build of all also takes a screenshot it can't embed. The
        tests stay exact by leaving that case out."""
        if self.screenshot(name) and not self.small_image(name):
            self.put(self.keys(name)["thumb"][0], "thumb")

    def download(self, name: str, tier: str) -> None:
        if keys := self.keys(name)[tier]:
            self.put(self.rng.choice(keys), tier, suffix=".heic" if tier == "original" and self.rng.random() < 0.3 else ".jpg")

    def change(self) -> str:
        """One change of the kind a sync or a download makes, to a photo chosen at random."""
        rng = self.rng
        what = rng.choice(["add"] * 3 + ["edit"] * 3 + ["download"] * 6 + ["evict"] * 2 + [
            "adjust", "redate", "hide", "delete", "expunge", "screenshot", "person", "crop"])
        if what == "add" or not self.names:
            self.add()
            return "add"
        name = rng.choice(self.names)
        self.versions += 1
        if what == "edit":  # a new picture: its vector, text and faces are of the old one
            self.sql("UPDATE masters SET thumb_checksum = ? WHERE master_id = ?", f"{name}-k{self.versions}", f"m-{name}")
            for tier in rng.choice([("thumb",), ("preview",), ("thumb", "preview"), ()]):
                self.download(name, tier)
        elif what == "adjust":  # edited in Photos: another medium, and no original
            edited = rng.choice(["", f"{name}-e{self.versions}"])
            self.sql("UPDATE assets SET edited_checksum = ?, has_adjustments = ? WHERE asset_id = ?", edited, bool(edited), name)
        elif what == "redate":
            self.sql("UPDATE assets SET capture_epoch_ms = ? WHERE asset_id = ?", rng.randrange(5), name)
        elif what in ("hide", "delete"):
            column = {"hide": "is_hidden", "delete": "is_deleted"}[what]
            self.sql(f"UPDATE assets SET {column} = 1 - {column} WHERE asset_id = ?", name)
        elif what == "expunge":  # and some come back, with a new rowid
            if self.sql("DELETE FROM assets WHERE asset_id = ? RETURNING 1", name):
                return what
            self.sql("INSERT INTO assets (source_id, asset_id, master_id, capture_epoch_ms) VALUES ('icloud', ?, ?, ?)",
                     name, f"m-{name}", rng.randrange(5))
        elif what == "download":
            self.download(name, rng.choice(["thumb", "thumb", "preview", "display", "display", "original"]))
        elif what == "evict":
            tier = rng.choice(["thumb", "preview", "display", "original"])
            for key in self.keys(name)[tier]:
                self.evict(key, tier)
        elif what == "screenshot":
            self.sql("UPDATE assets SET media_kinds = (media_kinds | ?) - (media_kinds & ?) WHERE asset_id = ?", chitra_index.SCREENSHOT, chitra_index.SCREENSHOT, name)
        elif what == "person":
            person = f"person{self.versions}"
            crops = [f"1 1 1 1\nface {rng.choice(FACES)}".encode() if rng.random() < 0.7 else None for _ in range(2)]
            self.library.add_person(person, rng.choice(["Ana", ""]), *crops)
        elif what == "crop":  # one arrives, or changes
            for crop, in self.sql("SELECT crop_id FROM face_crops ORDER BY crop_id LIMIT 1 OFFSET ?", rng.randrange(4)):
                self.library.write_crop(crop, f"1 1 1 1\nface {rng.choice(FACES)}".encode())
                self.sql("UPDATE face_crops SET cached = 1 WHERE crop_id = ?", crop)
        if what != "add":
            self.keep_screenshots_seen(name)
        return what

    def ids(self) -> list[str]:
        """Every photo the catalog has, live or not."""
        return [asset for asset, in self.sql("SELECT asset_id FROM assets WHERE source_id = 'icloud' ORDER BY asset_id")]


class Index:
    """The index of one copy of the library's data folder, read as the app and a test would."""

    def __init__(self, data: Path):
        self.data = data

    def sql(self, statement: str, *values) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.data / "index.db")) as db, db:
            return db.execute(statement, values).fetchall()

    def rows(self) -> dict[str, list[tuple]]:
        """Every row of each photo in every table, row numbers included."""
        rows = {}
        for sql in ("SELECT asset_id, 'embeddings', rowid, * FROM embeddings",
                    "SELECT asset_id, 'ocr', * FROM ocr",
                    "SELECT o.asset_id, 'ocr_text', t.rowid, t.text FROM ocr_text t JOIN ocr o ON o.id = t.rowid",
                    "SELECT asset_id, 'face_photos', * FROM face_photos",
                    "SELECT p.asset_id, 'faces', f.* FROM faces f JOIN face_photos p ON p.id = f.photo",
                    "SELECT p.asset_id, 'face_names', n.* FROM face_names n JOIN face_photos p ON p.id = n.photo",
                    "SELECT asset_id, 'lacking' FROM lacking"):
            for asset, *row in self.sql(sql):
                rows.setdefault(asset, []).append(tuple(row))
        return rows

    def contents(self) -> dict:
        """What the index says, without its row numbers, which depend on the order photos came in."""
        photos = {}
        for asset, *row in self.sql("SELECT asset_id, image_key, vector, rendition FROM embeddings"):
            photos.setdefault(asset, {})["embedding"] = tuple(row)
        for asset, *row in self.sql("SELECT o.asset_id, o.state, o.image_key, o.rule, o.model, o.rendition, o.medium_key, "
                                    "o.width, o.height, o.bad_medium, t.text FROM ocr o LEFT JOIN ocr_text t ON t.rowid = o.id"):
            photos.setdefault(asset, {})["text"] = tuple(row)
        for asset, *row in self.sql("SELECT asset_id, state, image_key, model, rendition, medium_key, width, height, "
                                    "bad_medium FROM face_photos"):
            photos.setdefault(asset, {})["faces"] = tuple(row)
        for asset, *row in self.sql("SELECT p.asset_id, f.n, f.x, f.y, f.width, f.height, f.score, f.vector "
                                    "FROM faces f JOIN face_photos p ON p.id = f.photo ORDER BY p.asset_id, f.n"):
            photos.setdefault(asset, {}).setdefault("found", []).append(tuple(row))
        for asset, *row in self.sql("SELECT p.asset_id, n.n, n.person, n.score FROM face_names n "
                                    "JOIN face_photos p ON p.id = n.photo ORDER BY p.asset_id, n.n"):
            photos.setdefault(asset, {}).setdefault("names", []).append(tuple(row))
        orphans = self.sql("SELECT (SELECT COUNT(*) FROM ocr_text WHERE rowid NOT IN (SELECT id FROM ocr)), "
                           "(SELECT COUNT(*) FROM faces WHERE photo NOT IN (SELECT id FROM face_photos)), "
                           "(SELECT COUNT(*) FROM face_names WHERE NOT EXISTS (SELECT 1 FROM faces f "
                           "WHERE f.photo = face_names.photo AND f.n = face_names.n))")[0]
        return {"photos": photos, "orphans": orphans, "meta": dict(self.sql("SELECT key, value FROM meta")),
                "lacking": self.lacking(), "crops": self.sql("SELECT * FROM face_crops ORDER BY crop_id")}

    def lacking(self) -> set[str]:
        return {asset for asset, in self.sql("SELECT asset_id FROM lacking")}

    def meta(self, key: str) -> int | None:
        return next((int(value) for value, in self.sql("SELECT value FROM meta WHERE key = ?", key)), None)

    def name_every_face(self) -> None:
        """Gives every face a name, as naming would (here it is left out), to see which names a build removes."""
        self.sql("INSERT OR REPLACE INTO face_names SELECT photo, n, 'person-' || n, 0.5 FROM faces")
        self.sql("INSERT OR REPLACE INTO meta VALUES ('names', 'fake-faces'), ('names_inputs', 'all')")


class BatchesTest(WorkerTest):
    def setUp(self):
        super().setUp()
        self.fired: dict[str, int] = {}  # how many builds each way to stop them stopped

    def run_build(self, data: Path, *argv: str) -> tuple[int, dict | None]:
        """The exit code and the `done` event of a build of the library in `data`, with the shared cache."""
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = chitra_index.main(["build", "--json-progress", *argv, "--data-dir", str(data),
                                      "--cache-dir", str(self.library.cache)], self.model, self.ocr, self.faces)
        lines = [json.loads(line) for line in out.getvalue().splitlines()]
        self.assertIn(code, (0, 130), lines)
        return code, lines[-1] if code == 0 else None

    def leaving_others(self):
        """A build of all without its last stage."""
        real = chitra_index.texts_to_read
        return mock.patch.object(chitra_index, "texts_to_read",
                                 lambda *args: real(*args) if args[-1] else iter(()))

    def stopped(self, rng: random.Random):
        """A way to stop a build, as Ctrl+C or the app does: as a stage begins, or the first or second time a model is
        given photos in a stage (a batch of them to embed, or one to read the text or faces of). Notes which in
        self.fired when it does."""
        stage = rng.choice(["embed_photos", "choose_for_text", "read_text", "read_faces", "count_needs_thumbnail",
                            *["images"] * 2, *["text"] * 5, *["faces"] * 3])
        cls, name = {"images": (FakeImages, "embed"), "text": (FakeReader, "read"),
                     "faces": (FakeFaceReader, "read")}.get(stage, (chitra_index, stage))
        real, calls, stop_at = getattr(cls, name), [], 1 if cls is chitra_index else rng.choice([1, 1, 2])

        def stopping(*args):
            calls.append(1)
            if len(calls) == stop_at:
                self.fired[stage] = self.fired.get(stage, 0) + 1
                raise chitra_index.Cancelled
            return real(*args)
        return mock.patch.object(cls, name, stopping)

    def batch(self, index: Index, library: RandomLibrary, named: set[str], rng: random.Random) -> dict:
        """Builds the photos named, as `chitra index --fetch` does, maybe stopped once first and then run again; checks
        that the rows of all others stay as they were. Returns the `done` event and whether a run was stopped."""
        argv = [f"--photo={name}" for name in sorted(named)]
        before, newest = index.rows(), index.meta("newest")
        came = {asset for asset, in library.sql("SELECT asset_id FROM assets WHERE rowid > ? AND source_id = 'icloud' "
                                                "AND is_deleted = 0 AND is_hidden = 0", newest)}
        stopped, stop = False, rng.random() < 0.4
        while True:
            fired = sum(self.fired.values())
            with self.stopped(rng) if stop else contextlib.nullcontext():
                code, done = self.run_build(index.data, *argv)
            # Stopped exactly when the stop was reached; a build that didn't reach it is the batch's own run.
            stopping = sum(self.fired.values()) > fired
            self.assertEqual(code, 130 if stopping else 0)
            after = index.rows()
            # Every row of a photo not named stays as it was, row numbers included. The only change: a photo that came
            # after the last count is counted as lacking (Catalog::notIndexed counts it so too).
            for asset in (before.keys() | after.keys() | came) - named:
                kept = [row for row in before.get(asset, []) if row != ("lacking",)]
                if asset in came or ("lacking",) in before.get(asset, []):
                    kept.append(("lacking",))
                self.assertEqual(sorted(after.get(asset, []), key=repr), sorted(kept, key=repr), asset)
            self.assertEqual(index.meta("lacking"), len(index.lacking()))  # what a search says it lacks
            if not stopping:
                return {**done, "stopped": stopped}
            stopped, stop = True, False

    def expected_left(self, index: Index, named: set[str]) -> dict:
        """What is left of these photos by the counts of the build of all, from its index."""
        catalog, cache = index.data / "catalog.db", self.library.cache
        photos = [photo for photo in chitra_index.live_photos(catalog) if photo.asset_id in named]
        with contextlib.closing(sqlite3.connect(index.data / "index.db")) as db:
            texts, seen, known = chitra_index.ocr_rows(db), chitra_index.face_rows(db), chitra_index.embedded_rows(db)
        text = chitra_index.text_known(texts, self.ocr, [p for p in photos if p.id in texts], cache)
        faces = chitra_index.faces_known(seen, self.faces, [p for p in photos if not p.video], cache)
        thumbs = chitra_index.count_needs_thumbnail(cache, photos, known, seen, self.faces)
        return {path: thumbs if path == "needs_thumbnail" else (text if path.startswith("text") else faces)[path.partition(".")[2]]
                for path in LEFT}

    def assertBuiltWhole(self, index: Index, library: RandomLibrary) -> None:
        """What a build of all leaves, whatever came before it: nothing of a photo that is gone, nothing of an old
        picture, and the count of those that lack a vector."""
        photos = {p.asset_id: p for p in chitra_index.live_photos(index.data / "catalog.db")}
        with contextlib.closing(sqlite3.connect(index.data / "index.db")) as db:
            known, texts, seen = chitra_index.embedded_rows(db), chitra_index.ocr_rows(db), chitra_index.face_rows(db)
        self.assertEqual(index.contents()["orphans"], (0, 0, 0))
        for rows in (known, texts, seen):
            self.assertLessEqual({asset for _, asset in rows}, photos.keys())
        for rows in (texts, seen):
            self.assertEqual([asset for (_, asset), row in rows.items() if chitra_index.outdated(row, photos[asset])], [])
        lacking = {asset for asset, p in photos.items() if not chitra_index.embedded(known.get(p.id), p)}
        self.assertEqual(index.lacking(), lacking)
        self.assertEqual(index.meta("lacking"), len(lacking))
        self.assertEqual(index.meta("newest"), library.sql("SELECT COALESCE(MAX(rowid), 0) FROM assets")[0][0])

    def test_batches_of_named_photos_end_as_a_build_of_all(self):
        """The photos of a library built in batches, all named once in some order and partition, against a build of
        all; also batches of some, then a build of all; also batches with changes in between."""
        seen = {"partition": 0, "some, then all": 0, "changing": 0, "stopped": 0}
        for seed in range(4):
            rng = random.Random(822_000 + seed)
            (root := self.library.data.parent / f"seed{seed}").mkdir()
            self.library = Library(root)
            library = RandomLibrary(self.library, rng)
            whole, batched = self.library.data.parent / "whole", self.library.data
            index = Index(batched)
            for _ in range(6):
                library.add()
            self.run_build(batched)
            for round_ in range(20):
                with self.subTest(seed=seed, round=round_):
                    changes = [library.change() for _ in range(rng.randint(3, 12))]
                    index.name_every_face()
                    shutil.rmtree(whole, ignore_errors=True)
                    shutil.copytree(batched, whole)
                    mode = rng.choice(["partition", "partition", "some, then all", "changing"])
                    seen[mode] += 1
                    if mode == "changing":  # downloads and syncs come between batches: no build of the same state
                        for _ in range(rng.randint(1, 4)):
                            named = set(rng.sample(library.names, rng.randint(1, min(4, len(library.names)))))
                            seen["stopped"] += self.batch(index, library, named | {"unknown"}, rng)["stopped"]
                            library.change()
                        self.run_build(batched)
                        self.assertBuiltWhole(index, library)
                        continue
                    # Batches leave the photos not chosen for their text to a build of all (#993), which comes at the end.
                    with self.leaving_others() if mode == "partition" else contextlib.nullcontext():
                        code, all_done = self.run_build(whole)
                    reference = Index(whole)
                    self.assertBuiltWhole(reference, library)
                    if mode == "partition":
                        ids = sorted({*library.ids(), *(asset for asset in index.rows())})
                        rng.shuffle(ids)
                        cuts = sorted(rng.sample(range(1, len(ids)), rng.randint(0, min(5, len(ids) - 1))))
                        batches = [set(ids[a:b]) for a, b in zip([0, *cuts], [*cuts, len(ids)])]
                        dones = [self.batch(index, library, named, rng) for named in batches]
                        seen["stopped"] += sum(done["stopped"] for done in dones)
                        self.assertEqual(index.contents(), reference.contents(), changes)
                        for named, done in zip(batches, dones):
                            self.assertEqual({path: field(done, path) for path in LEFT}, self.expected_left(reference, named))
                        for path in LEFT:
                            self.assertEqual(sum(field(done, path) for done in dones), field(all_done, path), path)
                        if not any(done["stopped"] for done in dones):  # else the stopped run did some of the work
                            for path in WORK:
                                self.assertEqual(sum(field(done, path) for done in dones), field(all_done, path), path)
                            for stage in ("", "text.", "faces."):  # what ran the models, if anything did
                                self.assertEqual({field(done, f"{stage}provider") for done in dones} - {None},
                                                 {field(all_done, f"{stage}provider")} - {None}, stage)
                        self.assertEqual({done["names"] for done in dones}, {None})
                        (_, done), (_, all_done) = self.run_build(batched), self.run_build(whole)
                        self.assertEqual(field(done, "text.read"), field(all_done, "text.read"))
                        self.assertEqual(index.contents(), reference.contents(), changes)
                    else:
                        for _ in range(rng.randint(1, 4)):
                            named = set(rng.sample(library.names, rng.randint(1, min(5, len(library.names)))))
                            seen["stopped"] += self.batch(index, library, named | {"unknown"}, rng)["stopped"]
                        _, done = self.run_build(batched)
                        self.assertEqual(index.contents(), reference.contents(), changes)
                        for path in LEFT + ("skipped_no_image", "pending"):
                            self.assertEqual(field(done, path), field(all_done, path), path)
        # Each way and each stop came up, more than once.
        self.assertGreater(min(seen.values()), 5, seen)
        self.assertEqual(len(self.fired), 8, self.fired)
        self.assertGreater(min(self.fired.values()), 1, self.fired)

    def test_what_a_fetch_says_is_left_is_what_larger_lists(self):
        """`chitra index --fetch` counts the photos left from the `larger` list it began with and the batches' `done`
        events, as fetchLarger() in src/cliindex.cpp does, instead of reading the library again. That count must be
        what `larger` lists after the fetch."""
        def needing(done: dict, size: str) -> int:  # as in fetchLarger()
            if size == "thumb":
                return done["faces"]["needs_larger"] + done["needs_thumbnail"]
            return done["text"]["needs_larger"] + done["text"]["thumbnail_only"]

        fetches = {"thumb": 0, "medium": 0, "left": 0, "none left": 0}
        for seed in range(3):
            rng = random.Random(829_000 + seed)
            (root := self.library.data.parent / f"seed{seed}").mkdir()
            self.library = Library(root)
            library = RandomLibrary(self.library, rng)
            for _ in range(10):
                library.add()
            for round_ in range(12):
                with self.subTest(seed=seed, round=round_):
                    for _ in range(rng.randint(2, 8)):
                        library.change()
                    built, size = self.build(), rng.choice(["thumb", "medium"])
                    listed = self.larger(size)
                    self.assertEqual(needing(built, size), len(listed))  # with none, the command doesn't list
                    remaining, wanted = len(listed), listed[:rng.randint(1, max(1, len(listed)))]
                    for at in range(0, len(wanted), step := rng.randint(1, 4)):
                        # Some downloads fail; the others bring an image, maybe a damaged one, maybe without text.
                        looked = [name for name in wanted[at:at + step] if rng.random() < 0.8]
                        for name in looked:
                            tier = "thumb" if size == "thumb" else "display"
                            library.put(rng.choice(library.keys(name)[tier]), tier)
                        if looked:
                            done = self.build(*(f"--photo={name}" for name in looked))
                            remaining += needing(done, size) - len(looked)
                    self.assertEqual(remaining, len(self.larger(size)), (size, wanted))
                    fetches[size] += bool(wanted)
                    fetches["left" if remaining else "none left"] += bool(wanted)
        self.assertGreater(min(fetches.values()), 5, fetches)


if __name__ == "__main__":
    unittest.main()
