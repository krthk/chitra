"""Who each face is (#679): the image index worker names every face once, from iCloud's reference pictures and the
faces somebody confirmed in Apple Photos, and stores the names for the app to look up. With invented people and
vectors; tests/test_index_model.py runs the real face models.

Naming needs numpy, as the worker has in its own environment: CMakeLists.txt runs this with it, and elsewhere it skips."""
from __future__ import annotations

import contextlib
import json
import sqlite3
import unittest
from unittest import mock

from index_worker import HAS_NUMPY, WorkerTest, chitra_index

if HAS_NUMPY:
    import numpy as np

YEAR_MS = 365.25 * 86400e3
NOBODY = -1


def unit(*values) -> np.ndarray:
    v = np.array(values, np.float32)
    return v / np.linalg.norm(v)


def like(base: np.ndarray, likeness: float, away: np.ndarray) -> np.ndarray:
    """A vector this alike to `base` (of unit length), turned towards `away` (at right angles to it)."""
    return (likeness * base + np.sqrt(1 - likeness ** 2) * away).astype(np.float32)


def axis(i: int, dim: int = 16) -> np.ndarray:
    v = np.zeros(dim, np.float32)
    v[i] = 1
    return v


class Faces:
    """Faces to name, one photo each unless said, and the people's reference pictures."""

    def __init__(self):
        self.vectors, self.years, self.photos = [], [], []
        self.refs, self.ref_person = [], []

    def add(self, vector, year: float, photo: int | None = None) -> int:
        self.vectors.append(vector)
        self.years.append(year)
        self.photos.append(len(self.photos) + 1000 if photo is None else photo)
        return len(self.vectors) - 1

    def ref(self, vector, person: int) -> None:
        self.refs.append(vector)
        self.ref_person.append(person)

    def name(self, labels=(), nots=(), people=2):
        return chitra_index.name_faces(np.array(self.vectors), np.array(self.years, np.float64), np.array(self.photos),
                                       np.array(self.refs, np.float32).reshape(-1, len(self.vectors[0])), self.ref_person,
                                       list(labels), list(nots), people)


def siblings() -> tuple[Faces, list[int], list[int]]:
    """A and B look alike as babies, four years apart. A's reference picture is of A as a baby, B's of B older. The
    faces of baby B are more like A's picture than like B's: today's rule gives them to A."""
    faces = Faces()
    baby, older = axis(0), axis(1)
    rng = np.random.default_rng(1)

    def near(base, likeness):
        away = rng.normal(size=16).astype(np.float32)
        away -= away.dot(base) * base
        return like(base, likeness, away / np.linalg.norm(away))

    a_picture = near(baby, 0.97)
    faces.ref(a_picture, 0)
    faces.ref(older, 1)
    a = [faces.add(near(a_picture, 0.97), 2020.2 + 0.02 * i) for i in range(8)]
    b = [faces.add(near(baby, 0.9), 2024.6 + 0.02 * i) for i in range(8)]
    for i in range(6):
        faces.add(near(older, 0.95), 2026.5 + 0.02 * i)
    return faces, a, b


@unittest.skipUnless(HAS_NUMPY, "naming the faces needs numpy")
class NameFacesTest(unittest.TestCase):
    def test_a_confirmed_face_names_its_look_alikes_of_those_months(self):
        faces, a, b = siblings()
        today, _ = faces.name()
        self.assertEqual(set(today[b]), {0})  # all wrong: the gap the method closes
        owner, score = faces.name(labels=[(b[0], 1)])
        self.assertEqual((list(owner[a]), list(owner[b])), ([0] * 8, [1] * 8))
        self.assertEqual(score[b[0]], 1)  # confirmed
        self.assertTrue(all(0.65 <= s < 1 for s in score[b[1:]]), score[b])  # the strongest link to one of theirs

    def test_a_face_said_not_to_be_someone_is_never_theirs(self):
        faces, a, b = siblings()
        lone = faces.add(like(faces.refs[0], 0.9, axis(5)), 2016.0)  # like A's picture, linked to nobody
        self.assertEqual(faces.name()[0][lone], 0)
        owner, score = faces.name(nots=[(lone, 0)])
        self.assertEqual((owner[lone], score[lone]), (NOBODY, 0))
        # Also a face confirmed as B among A's look-alikes of its months, where A's name would win otherwise.
        crowd = faces.add(like(faces.refs[0], 0.95, axis(6)), 2020.3)
        owner, score = faces.name(labels=[(crowd, 1)], nots=[(crowd, 0)])
        self.assertEqual((owner[crowd], score[crowd]), (1, 1))
        self.assertEqual(list(owner[a]), [0] * 8)

    def test_a_person_is_in_a_photo_once(self):
        faces = Faces()
        faces.ref(axis(0), 0)
        faces.ref(axis(1), 1)
        for i in range(5):  # the faces the pictures name first, years away
            faces.add(like(axis(0), 0.99, axis(8 + i)), 2010.0)
            faces.add(like(axis(1), 0.99, axis(8 + i)), 2011.0)
        surest = faces.add(like(axis(0), 0.9, axis(2)), 2020.0, photo=7)
        other = faces.add(like(axis(0), 0.55, unit(0, 0.7, 0, 1, *[0] * 12)), 2020.0, photo=7)  # a little like B too
        third = faces.add(like(axis(0), 0.5, axis(4)), 2020.0, photo=7)  # like A alone
        self.assertGreater(0.55, float(faces.vectors[other] @ axis(1)), 0.46)
        owner, score = faces.name()
        self.assertEqual(list(owner[[surest, other, third]]), [0, 1, NOBODY])
        self.assertAlmostEqual(float(score[other]), float(faces.vectors[other] @ axis(1)), places=5)

    def test_a_face_no_name_reaches_goes_by_its_nearest_reference_picture(self):
        faces = Faces()
        faces.ref(axis(0), 0)
        faces.ref(axis(1), 1)
        for i in range(6):  # the faces the pictures name first, far from the others
            faces.add(like(axis(0), 0.99, axis(8 + i)), 2010.0 + i)
        alike = faces.add(like(axis(1), 0.5, axis(3)), 2020.0)
        faint = faces.add(like(axis(1), 0.45, axis(3)), 2020.0)
        owner, score = faces.name()
        self.assertEqual(list(owner[[alike, faint]]), [1, NOBODY])
        self.assertAlmostEqual(float(score[alike]), 0.5, places=5)

    def test_two_copies_of_a_photo_are_no_more_alike_than_one(self):
        faces = Faces()
        faces.ref(axis(0), 0)
        for i in range(6):
            faces.add(like(axis(0), 0.99, axis(8 + i)), 2010.0)
        twin = like(axis(0), 0.9, axis(5)) * 1.0002  # in float16, as stored, a vector's length is off by a hair
        faces.add(twin, 2010.0)
        faces.add(twin.copy(), 2010.0)
        _, score = faces.name()
        self.assertLessEqual(float(np.max(score)), 1)

    def test_undated_photos_take_part_without_links(self):
        faces, a, b = siblings()
        undated = faces.add(like(axis(1), 0.8, axis(5)), np.nan)
        confirmed = faces.add(like(axis(0), 0.96, axis(6)), np.nan)
        owner, score = faces.name(labels=[(confirmed, 1)])
        self.assertEqual((owner[undated], owner[confirmed], score[confirmed]), (1, 1, 1))
        self.assertEqual(list(owner[a]), [0] * 8)

    def test_nobody_with_a_name_names_nothing(self):
        faces, _, _ = siblings()
        owner, score = chitra_index.name_faces(np.array(faces.vectors), np.array(faces.years), np.array(faces.photos),
                                               np.zeros((0, 16), np.float32), [], [], [], 0)
        self.assertEqual((set(owner), set(score)), ({NOBODY}, {0}))

    def test_links_hold_a_few_pairs_of_each_face_however_alike_they_all_are(self):
        # A child with thousands of faces in a few months, all alike: once, every pair above the bar was kept.
        n, rows, columns = 3000, 64, 256
        vec = np.tile(axis(0), (n, 1))
        pieces = []

        def piece(a, b):
            pieces.append((len(a), len(b)))
            return a @ b.T

        with mock.patch.object(chitra_index, "LINK_ROWS", rows), mock.patch.object(chitra_index, "LINK_COLUMNS", columns), \
                mock.patch.object(chitra_index, "link_piece", piece):
            lo, hi, w = chitra_index.face_links(vec, np.full(n, 2020.0), np.arange(n))
        self.assertLessEqual(max(r for r, _ in pieces), rows)
        self.assertLessEqual(max(c for _, c in pieces), columns)
        self.assertGreater(len(lo), n)  # each found some
        self.assertLessEqual(len(lo), chitra_index.NAME_LINKS * n)
        self.assertFalse(np.any(lo == hi))


# --- in a build, from the catalog ------------------------------------------------------------------------------

A, B = "face 1 0 0 0", "face 0 1 0 0"


@unittest.skipUnless(HAS_NUMPY, "naming the faces needs numpy")
class NamesInBuildTest(WorkerTest):
    def setUp(self):
        super().setUp()
        self.library.add_person("ana", "Ana", b"1 1 1 1\n" + A.encode())
        self.library.add_person("bo", "Bo", b"1 1 1 1\n" + B.encode())

    def photo(self, asset: str, *faces: str, year: float = 2020.0) -> None:
        self.library.add(asset, "\n".join(["1 1 0 0", "size 100 100", *faces]).encode(),
                         capture_epoch_ms=int((year - 1970) * YEAR_MS))

    def names(self) -> dict[tuple[str, int], tuple[str, float]]:
        return {(asset, n): (person, round(score, 2)) for asset, n, person, score in self.index(
            "SELECT p.asset_id, f.n, f.person, f.score FROM face_names f JOIN face_photos p ON p.id = f.photo")}

    def confirm(self, asset: str, n: int, person: str, x: float, y: float, not_person: str = "") -> None:
        self.library.sql("INSERT INTO asset_faces VALUES ('icloud', ?, ?, ?, ?, ?, 0.1, ?)", asset, n, person, x, y, not_person)

    def test_faces_are_named_once_and_again_when_what_they_are_named_from_changes(self):
        self.photo("ana", f"{A} @ 10 10")
        self.photo("both", f"{A} @ 10 10", "face 1 2 0 0 @ 60 60")
        self.photo("bo", "face 1 9 0 0 @ 40 40", year=2024.0)
        done = self.build()
        self.assertEqual(self.names(), {("ana", 0): ("ana", 1.0), ("both", 0): ("ana", 1.0), ("both", 1): ("bo", 0.89),
                                        ("bo", 0): ("bo", 0.99)})
        self.assertEqual(done["names"]["named"], 4)
        self.assertEqual(self.status()["faces"]["names_due"], False)
        self.assertIsNone(self.build()["names"])  # nothing changed

        changes = {
            "a name taken away": "UPDATE people SET full_name = '' WHERE person_id = 'bo'",
            "a merge": "UPDATE people SET merge_target = 'ana' WHERE person_id = 'bo'",
            "a reference picture": "INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES ('icloud', 'ana-9', 'ana', 1)",
            "a confirmed face": "INSERT INTO asset_faces VALUES ('icloud', 'bo', 0, 'ana', 0.45, 0.45, 0.1, '')",
            "a date": "UPDATE assets SET capture_epoch_ms = 0 WHERE asset_id = 'ana'",
        }
        for change, sql in changes.items():
            with self.subTest(change=change):
                if change == "a reference picture":
                    self.library.write_crop("ana-9", b"1 1 1 1\nface 1 1 0 0")
                self.library.sql(sql)
                # Work for the next build, which the app starts by itself: a new reference picture is looked at first.
                faces = self.status()["faces"]
                self.assertTrue(faces["names_due"] or faces["crops"] > 0, faces)
                self.assertIsNotNone(self.build()["names"])
                self.assertEqual(self.status()["faces"]["names_due"], False)
                self.assertIsNone(self.build()["names"])
        self.assertEqual(self.names()[("bo", 0)], ("ana", 1.0))  # merged, and confirmed as Ana
        self.library.sql("UPDATE people SET full_name = 'Anna' WHERE person_id = 'ana'")
        self.assertEqual(self.status()["faces"]["names_due"], False)  # another spelling changes nobody's faces

    def test_a_confirmed_face_counts_where_the_index_found_one(self):
        self.photo("p", f"{A} @ 10 10", f"{B} @ 60 60")
        self.photo("q", f"{A} @ 10 10")
        before = self.build()
        self.assertEqual(self.names(), {("p", 0): ("ana", 1.0), ("p", 1): ("bo", 1.0), ("q", 0): ("ana", 1.0)})
        self.confirm("q", 0, "bo", 0.5, 0.5)  # nowhere near its face
        self.confirm("gone", 0, "bo", 0.15, 0.15)  # a photo the index doesn't have
        self.confirm("p", 1, "nobody-named", 0.15, 0.15)
        self.assertEqual(self.build()["names"]["confirmed"], 0)
        self.assertEqual(self.names(), {("p", 0): ("ana", 1.0), ("p", 1): ("bo", 1.0), ("q", 0): ("ana", 1.0)})
        # 0.07 from the centre of B's face, counting from the top: iCloud's y from the bottom is turned by the sidecar.
        self.confirm("p", 0, "ana", 0.7, 0.7)
        self.assertEqual(self.build()["names"]["confirmed"], 1)
        # Confirmed, it is the surest: Ana is in a photo once.
        self.assertEqual(self.names(), {("p", 1): ("ana", 1.0), ("q", 0): ("ana", 1.0)})
        self.assertEqual(before["names"]["confirmed"], 0)

    def test_a_correction_keeps_a_face_from_whom_it_is_not(self):
        self.photo("p", f"{A} @ 10 10")
        self.photo("q", f"{A} @ 10 10")
        self.build()
        self.confirm("p", 0, "", 0.15, 0.15, not_person="ana")
        self.build()
        self.assertEqual(self.names(), {("q", 0): ("ana", 1.0)})

    def test_names_of_faces_read_again_are_forgotten_until_the_next_build_names_them(self):
        self.photo("p", f"{A} @ 10 10")
        self.photo("q", f"{B} @ 10 10")
        self.build()
        self.library.sql("UPDATE masters SET thumb_checksum = 'edited' WHERE master_id = 'm-p'")
        self.library.cache_image("edited", "thumb", b"1 1 0 0\nsize 100 100\nface 0 1 0 0 @ 50 50")
        with mock.patch.object(chitra_index, "name_all_faces", return_value=None):  # as a build stopped before it
            self.build()
        self.assertEqual((self.names(), self.status()["faces"]["names_due"]), ({("q", 0): ("bo", 1.0)}, True))
        self.assertEqual(self.index("SELECT COUNT(*) FROM face_names"), [(1,)])  # none of faces that are gone
        self.build()
        self.assertEqual(self.names(), {("p", 0): ("bo", 1.0), ("q", 0): ("bo", 1.0)})
        # Read again from a larger image, the same photo in the same row: another face.
        self.library.cache_image("icloud|q", "display", b"1 1 0 0\nsize 100 100\nface 1 0 0 0 @ 50 50")
        with mock.patch.object(chitra_index, "name_all_faces", return_value=None):
            self.build()
        self.assertEqual((self.names(), self.status()["faces"]["names_due"]), ({("p", 0): ("bo", 1.0)}, True))
        self.build()
        self.assertEqual(self.names(), {("p", 0): ("bo", 1.0), ("q", 0): ("ana", 1.0)})

    def test_a_build_of_some_photos_names_nothing(self):
        self.photo("p", f"{A} @ 10 10")
        self.build()
        self.library.sql("UPDATE people SET full_name = '' WHERE person_id = 'ana'")
        self.assertIsNone(self.build("--photo", "p")["names"])
        self.assertEqual(self.status()["faces"]["names_due"], True)

    def test_an_index_from_before_names_gets_them(self):
        self.photo("p", f"{A} @ 10 10")
        self.build()
        with self.subTest("none"):
            self.index("DROP TABLE face_names")
            self.index("DELETE FROM meta WHERE key IN ('names', 'names_inputs')")
            self.assertEqual(self.status()["faces"]["names_due"], True)
            self.assertEqual(self.build()["names"]["named"], 1)
        with self.subTest("of another shape"):
            self.index("DROP TABLE face_names")
            self.index("CREATE TABLE face_names (photo INTEGER, person TEXT)")
            self.assertEqual(self.build()["names"]["named"], 1)
            self.assertEqual(self.names(), {("p", 0): ("ana", 1.0)})
        with self.subTest("of another face model"):
            self.faces.name = "fake-faces-2"
            self.build()
            self.assertEqual(self.index("SELECT value FROM meta WHERE key = 'names'"), [("fake-faces-2",)])


# --- what the app finds: the real binary, reading the names a real worker process stored --------------------------

import test_cli_index as cli  # noqa: E402  (a module: its tests don't run again here)


@unittest.skipUnless(HAS_NUMPY and cli.BINARY, "needs numpy, and CHITRA_BINARY set to the built chitra")
class NamesFoundTest(unittest.TestCase):
    setUp, run_cli, search, ids = cli.CliIndexTest.setUp, cli.CliIndexTest.run_cli, cli.CliIndexTest.search, cli.CliIndexTest.ids
    assertEqual = unittest.TestCase.assertEqual

    def make(self, confirmed: bool) -> None:
        self.env["CHITRA_INDEX_FACE_MODEL"] = "fake-faces 4 0.46"  # the real threshold, for the stand-in's vectors
        self.library.add_person("ana", "Ana", b"1 1 1 1\n" + A.encode())
        self.library.add_person("bo", "Bo", b"1 1 1 1\n" + B.encode())
        self.library.add_person("bo-later", "", merged_into="bo")  # as Photos makes one when a face is corrected
        for asset, year, faces in (("ana", 2020, [f"{A} @ 10 10"]), ("both", 2020, [f"{A} @ 10 10", f"{B} @ 60 60"]),
                                   ("kid", 2024.5, ["face 2 1 0 0 @ 40 40"]), ("kid2", 2024.6, ["face 0.55 0.45 0.7 0 @ 40 40"]),
                                   ("faint", 2020, ["face 0.44 0 0.898 0 @ 40 40"])):
            self.library.add(asset, "\n".join(["1 1 0 0", "size 100 100", *faces]).encode(), local_day=int(year) * 10000 + 101,
                             capture_epoch_ms=int((year - 1970) * YEAR_MS))
        if confirmed:  # "not Ana: Bo", on the photo of the younger one
            self.library.sql("INSERT INTO asset_faces VALUES ('icloud', 'kid', 0, 'bo-later', 0.45, 0.45, 0.1, 'ana')")
        run = self.run_cli("index", "--json")
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def people(self) -> dict[str, int]:
        run = self.run_cli("people", "--photos", "--json")
        self.assertEqual(run.returncode, 0, run.stderr)
        return {p["name"]: p["photos"] for p in json.loads(run.stdout)["people"]}

    def found(self, name: str, *more: str) -> dict[str, float]:
        return {a["id"]: round(a["person"], 2) for a in self.search("--person", name, *more)["assets"]}

    def test_the_stored_names_are_what_is_found(self):
        self.make(confirmed=True)
        # The younger one's photos go to Bo: one confirmed, the other along a link of 0.69 from it; neither to Ana.
        self.assertEqual(self.found("Bo"), {"kid": 1.0, "kid2": 0.69, "both": 1.0})
        self.assertEqual(self.found("Ana"), {"ana": 1.0, "both": 1.0})
        self.assertEqual(self.ids("--person", "Ana", "--person", "Bo"), ["both"])
        self.assertEqual(self.people(), {"Ana": 2, "Bo": 3})  # as many as a search finds
        # --min-score raises the bar; under the threshold nothing more is named.
        self.assertEqual(self.found("Ana", "--min-score", "0.4"), {"ana": 1.0, "both": 1.0})
        self.assertEqual(self.found("Bo", "--min-score", "0.9"), {"kid": 1.0, "both": 1.0})
        # Merged since the build: still found under the one merged into.
        self.library.sql("UPDATE people SET merge_target = 'ana' WHERE person_id = 'bo'")
        self.assertEqual(self.people(), {"Ana": 4})

    def test_an_index_without_names_answers_as_before(self):
        self.make(confirmed=True)
        named = (self.found("Bo"), self.people())
        with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db, db:
            db.execute("DELETE FROM meta WHERE key = 'names'")
        # Today's rule: whose reference picture a face is most like, the confirmed faces unknown.
        self.assertEqual(self.found("Bo"), {"both": 1.0})
        self.assertEqual(self.found("Ana", "--min-score", "0.4"), {"ana": 1.0, "both": 1.0, "kid": 0.89, "kid2": 0.55, "faint": 0.44})
        self.assertEqual(self.people(), {"Ana": 4, "Bo": 1})
        self.assertNotEqual(named, (self.found("Bo"), self.people()))
