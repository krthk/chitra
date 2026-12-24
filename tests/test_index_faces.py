"""Finding photos of a named person (#446) in the image index worker, with a stand-in for the face
models. tests/test_index_model.py runs the real ones."""
import contextlib
import os
from pathlib import Path
import signal
import sqlite3
import subprocess
import sys
import unittest
from unittest import mock

from index_worker import FakeFaceReader, WorkerTest, chitra_index

ANA, BO, EVA = b"face 1 0 0 0", b"face 0 1 0 0", b"face 0 0 1 0"


class FacesTest(WorkerTest):
    def add_photo(self, asset: str, *faces: bytes, **columns) -> None:
        self.library.add(asset, b"\n".join([b"1 1 0 0", *faces]), **columns)

    def person(self, name: str, *argv: str) -> list[str]:
        return self.query("--person", name, *argv)

    def people(self, *argv: str) -> dict:
        code, [answer] = self.run_worker("people", "--json", *argv)
        self.assertEqual(code, 0)
        return answer

    def index(self, sql: str, *values) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db, db:
            return db.execute(sql, values).fetchall()

    def test_photos_of_a_person_best_match_first(self):
        self.library.add_person("a", "Ana Díaz", b"1 1 1 1\n" + ANA)
        self.library.add_person("b", "Bo", b"1 1 1 1\n" + BO)
        self.add_photo("alone", b"face 9 1 0 0")
        self.add_photo("both", BO, ANA, b"face 3 1 0 0")  # and someone a little like Ana
        self.add_photo("other", EVA)
        self.add_photo("nobody")
        done = self.build()["faces"]
        self.assertEqual((done["read"], done["found"], done["failed"], done["waiting"]), (4, 5, 0, 0))
        code, [results] = self.run_worker("query", "--person", "ana  DÍAZ", "--json")
        self.assertEqual([(r["id"], sorted(r)) for r in results],
                         [("both", ["id", "person", "source"]), ("alone", ["id", "person", "source"])])
        self.assertAlmostEqual(results[0]["person"], 1, places=3)
        self.assertAlmostEqual(results[1]["person"], 9 / 82 ** 0.5, places=2)
        self.assertEqual(self.person("Ana Di\u0301az"), ["both", "alone"])  # as macOS may write it
        self.assertEqual(self.person("Bo"), ["both"])
        self.assertEqual(self.person("Bo", "--min-person", "0.1"), ["both"])  # "alone" is a little like Bo, but more like Ana
        self.assertEqual(self.person("Ana Díaz", "--min-person", "0.999"), ["both"])
        self.assertEqual(self.person("Ana Díaz", "--top", "1"), ["both"])

    def test_a_face_belongs_only_to_whom_it_is_most_like(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.library.add_person("b", "Bea", b"1 1 1 1\nface 9 3 0 0")  # a sister: 0.95 alike
        self.library.add_person("b2", "bea", b"1 1 1 1\nface 9 4 0 0")  # and another Bea, even more alike the first
        self.library.add_person("u", "", b"1 1 1 1\nface 9 2 0 0")  # who has no name takes nothing from the others
        self.add_photo("ana", b"face 9 1 0 0")
        self.add_photo("bea", b"face 8 3 0 0")
        self.add_photo("together", b"face 9 0 0 0", b"face 8 3 0 0")
        self.build()
        self.assertEqual(sorted(self.person("Ana")), ["ana", "together"])
        self.assertEqual(sorted(self.person("Bea")), ["bea", "together"])
        self.assertEqual(sorted(self.person("Ana", "--min-person", "0.1")), ["ana", "together"])
        self.assertEqual(sorted(self.person("Bea", "--min-person", "0.1")), ["bea", "together"])
        counts = self.people()["people"]
        self.assertEqual({p["id"]: p["photos"] for p in counts}, {"a": 2, "b": 2, "b2": 0})  # each face once
        # Someone named since the build counts at once, for the others too.
        self.library.sql("UPDATE people SET full_name = 'Uma' WHERE person_id = 'u'")
        self.assertEqual(self.person("Uma"), ["ana"])
        self.assertEqual(self.person("Ana"), ["together"])

    def test_a_search_asks_the_index_as_often_for_many_photos_as_for_few(self):
        for i in range(20):
            self.add_photo(f"p{i}", ANA)
        self.build()
        ana = [bytes.fromhex("003c000000000000")]
        with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db:
            def statements(call) -> int:
                asked = []
                db.set_trace_callback(asked.append)
                call()
                db.set_trace_callback(None)
                return len(asked)

            photos = [("icloud", f"p{i}") for i in range(20)]
            self.assertEqual(len(chitra_index.rank(db, ana[0], 50, photos)), 20)
            self.assertEqual(statements(lambda: chitra_index.rank(db, ana[0], 1, photos)),
                             statements(lambda: chitra_index.rank(db, ana[0], 1, photos[:2])))
            self.assertEqual(len(chitra_index.face_matches(db, self.faces, {"a": ana}, ["a"], 0.9)["a"]), 20)
            self.assertLess(statements(lambda: chitra_index.face_matches(db, self.faces, {"a": ana}, ["a"], 0.9)), 10)

    def test_a_reference_picture_that_fails_just_now_is_tried_again(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.add_photo("p", ANA)
        load, read = FakeFaceReader.load, FakeFaceReader.read

        def load_fails(reader, path):
            if "faces" in Path(path).parts:
                raise OSError(5, "Input/output error")
            return load(reader, path)

        def read_fails(reader, image):
            if image.startswith("1 1 1 1"):
                raise chitra_index.ReadFailed("out of memory")
            return read(reader, image)

        for name, failing in (("load", load_fails), ("read", read_fails)):
            with self.subTest(failing=name):
                with mock.patch.object(FakeFaceReader, name, failing):
                    self.build()
                    self.assertFails("no_face_crops", "query", "--person", "Ana", "--json")
                self.build()
                self.faces.looked_at.clear()
                self.assertEqual((self.person("Ana"), self.faces.looked_at), (["p"], []))  # from the index
                self.library.write_crop("a-0", b"1 1 1 1 \n" + ANA)  # another version, for the next round

    def test_a_catalog_from_before_people_has_none(self):
        self.add_photo("p", ANA)
        self.library.sql("DROP TABLE people")
        self.library.sql("DROP TABLE face_crops")
        self.assertEqual(self.build()["faces"]["found"], 1)
        self.assertFails("unknown_person", "query", "--person", "Ana", "--json")
        self.assertEqual(self.people(), {"people": [], "looked_at": 1, "of": 1})

    def test_what_is_left_counts_photos_of_an_older_model_and_those_with_only_a_preview(self):
        for i in range(3):
            self.add_photo(f"p{i}", ANA)
        self.library.add("small", b"1 0 0 0\n" + ANA, tier="preview")
        self.library.add("none", None)
        self.build()
        self.assertEqual(self.status()["faces"], {"found": 3, "read": 3, "failed": 0, "waiting": 1, "needs_larger": 1, "no_image": 1})
        self.faces.name = "fake-faces-2"
        done = self.build("--limit", "1")["faces"]
        self.assertEqual((done["read"], done["waiting"], done["needs_larger"]), (1, 3, 1))
        self.assertEqual(self.status()["faces"], {"found": 1, "read": 1, "failed": 0, "waiting": 3, "needs_larger": 1, "no_image": 1})

    def test_status_counts_the_faces_of_the_photos_it_counts(self):
        for asset in ("kept", "hidden", "deleted", "edited"):
            self.add_photo(asset, ANA, BO)
        self.build()
        self.library.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'hidden'")
        self.library.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'deleted'")
        self.library.sql("UPDATE masters SET thumb_checksum = 'new' WHERE master_id = 'm-edited'")
        self.assertEqual(self.status()["faces"], {"found": 2, "read": 1, "failed": 0, "waiting": 0, "needs_larger": 0, "no_image": 1})

    def test_the_best_of_several_reference_pictures_counts(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA, b"1 1 1 1\n" + EVA, b"1 1 1 1", None)
        for asset, face in (("young", ANA), ("old", EVA), ("other", BO)):
            self.add_photo(asset, face)
        self.build()
        self.assertEqual(sorted(self.person("Ana")), ["old", "young"])

    def test_people_merged_or_of_one_name_are_searched_together(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.library.add_person("old", "Annie", b"1 1 1 1\n" + BO, merged_into="older")
        self.library.add_person("older", "", merged_into="a")
        self.library.add_person("a2", "ana", b"1 1 1 1\n" + EVA)
        for asset, face in (("p1", ANA), ("p2", BO), ("p3", EVA)):
            self.add_photo(asset, face)
        self.build()
        self.assertEqual(sorted(self.person("Ana")), ["p1", "p2", "p3"])
        self.assertFails("unknown_person", "query", "--person", "Annie", "--json")
        counts = self.people()["people"]
        self.assertEqual(sorted(counts, key=lambda p: p["id"]), [{"id": "a", "photos": 2}, {"id": "a2", "photos": 1}])

    def test_one_of_two_people_of_a_name_is_searched_by_id(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.library.add_person("a2", "Ana", b"1 1 1 1\n" + EVA)
        for asset, face in (("p1", ANA), ("p3", EVA)):
            self.add_photo(asset, face)
        self.build()
        self.assertEqual(sorted(self.person("Ana")), ["p1", "p3"])
        self.assertEqual((self.person("a"), self.person("a2")), (["p1"], ["p3"]))
        self.assertFails("unknown_person", "query", "--person", "A2", "--json")  # an id is not a name: as it is

    def test_people_says_how_many_photos_were_looked_at_and_counts_one_library(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        for i in range(3):
            self.add_photo(f"p{i}", ANA)
        self.build()
        self.add_photo("new", ANA)
        self.library.sql("UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id IN ('p0', 'new')")
        ana = lambda photos: [{"id": "a", "photos": photos}]
        self.assertEqual(self.people(), {"people": ana(3), "looked_at": 3, "of": 4})
        self.assertEqual(self.people("--library", "personal"), {"people": ana(2), "looked_at": 2, "of": 2})
        self.assertEqual(self.people("--library", "shared"), {"people": ana(1), "looked_at": 1, "of": 2})

    def test_people_merged_in_a_circle_are_kept_apart(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA, merged_into="b")
        self.library.add_person("b", "Bo", b"1 1 1 1\n" + BO, merged_into="a")
        self.library.add_person("c", "Cy", b"1 1 1 1\n" + EVA, merged_into="a")
        self.assertEqual(chitra_index.stored_people(self.library.catalog),
                         {person: chitra_index.Person(name, [f"{person}-0"], False, False)
                          for person, name in (("a", "Ana"), ("b", "Bo"), ("c", "Cy"))})

    def test_someone_named_or_given_a_new_picture_after_the_build_is_found_without_another(self):
        self.library.add_person("a", "", b"1 1 1 1\n" + ANA)
        self.add_photo("p1", ANA)
        self.add_photo("p2", BO)
        self.build()
        self.assertFails("unknown_person", "query", "--person", "Ana", "--json")
        self.library.sql("UPDATE people SET full_name = 'Ana'")
        self.faces.looked_at.clear()
        self.assertEqual(self.person("Ana"), ["p1"])
        self.assertEqual(self.faces.looked_at, ["1 1 1 1\nface 1 0 0 0"])  # the crop, and no photo
        self.build()
        self.library.write_crop("a-0", b"9 9 9 9 \n" + BO)
        self.assertEqual(self.person("Ana"), ["p2"])
        self.build()
        self.faces.looked_at.clear()
        self.assertEqual(self.person("Ana"), ["p2"])
        self.assertEqual(self.faces.looked_at, [])  # from the index

    def test_reference_pictures_of_people_no_longer_named_leave_the_index(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.library.add_person("b", "", b"1 1 1 1\n" + BO)
        self.build()
        self.assertEqual(self.index("SELECT crop_id FROM face_crops"), [("a-0",)])
        self.library.sql("DELETE FROM people")
        self.build()
        self.assertEqual(self.index("SELECT crop_id FROM face_crops"), [])

    def test_someone_without_a_usable_reference_picture_is_said_so(self):
        self.library.add_person("a", "Ana", None)
        self.library.write_crop("a-0", b"1 1 1 1\n" + ANA)  # of the version before, perhaps of someone else
        self.library.add_person("b", "Bo", b"1 1 1 1")
        self.library.add_person("c", "Cy")
        self.library.add_person("d", "Di", b"damaged")
        self.add_photo("p", ANA)
        self.build()
        for name in ("Ana", "Bo", "Cy", "Di"):
            self.assertFails("no_face_crops", "query", "--person", name, "--json")

        def why(name: str) -> str:
            _, [failed] = self.run_worker("query", "--person", name, "--json")
            return failed["error"]["message"]

        for name in ("Bo", "Di"):  # the picture is here
            self.assertEqual(why(name), f"None of iCloud's reference pictures of {name} shows a face Chitra can use")
        for name in ("Ana", "Cy"):  # not downloaded, or iCloud has none
            self.assertIn("Chitra downloads those iCloud has when it syncs", why(name))
        # One of Bo's pictures isn't here yet: it may show the face.
        self.library.sql("INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES ('icloud', 'b-1', 'b', 0)")
        self.assertIn("Chitra downloads those iCloud has", why("Bo"))
        self.library.sql("DELETE FROM face_crops WHERE crop_id = 'b-1'")
        counts = self.people()["people"]
        self.assertEqual({p["photos"] for p in counts}, {None})
        self.assertFails("unknown_person", "query", "--person", "", "--json")  # not those without a name

    def test_a_face_needs_to_be_046_alike(self):
        self.faces.threshold = chitra_index.Faces.threshold  # the stand-in's own is far higher
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.add_photo("below", b"face 44 90 0 0")  # 0.44
        self.add_photo("above", b"face 48 88 0 0")  # 0.48
        self.build()
        self.assertEqual(self.person("Ana"), ["above"])
        counts = self.people()["people"]
        self.assertEqual(counts, [{"id": "a", "photos": 1}])
        self.assertEqual(self.person("Ana", "--min-person", "0.4"), ["above", "below"])

    def test_pets_are_not_matched_by_face(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.library.add_person("t", "Toto", b"1 1 1 1\nface 9 3 0 0")  # 0.95 alike Ana
        self.library.add_person("t2", "ana", b"1 1 1 1\n" + BO)  # a pet of the same name
        self.library.sql("UPDATE people SET detection_type = 3 WHERE person_id IN ('t', 't2')")
        self.add_photo("p", b"face 9 3 0 0")  # nearer the pet's picture than Ana's
        self.add_photo("q", BO)
        self.build()
        self.assertEqual(self.index("SELECT crop_id FROM face_crops"), [("a-0",)])
        self.assertEqual(self.person("Ana"), ["p"])
        self.assertFails("pets_not_supported", "query", "--person", "Toto", "--json")
        self.assertFails("pets_not_supported", "query", "--person", "Ana", "--person", "Toto", "--json")
        self.assertEqual(self.query("--person", "Toto", "Ana"), ["p"])  # any of them
        counts = self.people()["people"]
        self.assertEqual({p["id"]: p["photos"] for p in counts}, {"a": 1, "t": None, "t2": None})

    def test_matches_are_marked_when_even_the_best_is_doubtful(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.library.add_person("b", "Bo", b"1 1 1 1\n" + BO)
        self.add_photo("weak", b"face 48 0 88 0", local_day=20240101)  # 0.48 like Ana
        self.add_photo("sure", b"face 0 55 83 0", b"face 48 0 88 0", local_day=20230101)  # 0.55 like Bo
        self.build()

        def marked(*argv: str) -> list:
            _, [results] = self.run_worker("query", *argv, "--min-person", "0.4", "--json")
            return [(r["id"], r.get("person_weak")) for r in results]

        self.assertCountEqual(marked("--person", "ana"), [("weak", ["ana"]), ("sure", ["ana"])])
        self.assertEqual(marked("--person", "Bo"), [("sure", None)])
        self.assertEqual(marked("--person", "Bo", "--person", "Ana"), [("sure", ["Ana"])])
        self.assertEqual(marked("--person", "Ana", "--from", "2025-01-01"), [])

    def test_several_people_are_all_in_the_photo_or_any_of_them(self):
        for person, name, face in (("a", "Ana D\u00edaz", ANA), ("b", "Bo", BO), ("e", "Ana Eva", EVA)):
            self.library.add_person(person, name, b"1 1 1 1\n" + face)
        self.library.add_person("n", "Ana Nadie", None)
        self.add_photo("ana", ANA, local_day=20230101)
        self.add_photo("both", ANA, b"face 1 5 0 0", local_day=20240101)
        self.add_photo("eva-bo", EVA, BO, local_day=20250101)
        self.add_photo("bo", BO)
        self.build()
        self.assertEqual(self.person("Bo", "--person", "Ana D\u00edaz"), ["both"])
        code, [results] = self.run_worker("query", "--person", "Ana D\u00edaz", "--person", "Bo", "--json")
        self.assertAlmostEqual(results[0]["person"], 5 / 26 ** 0.5, places=2)  # the less sure of the two
        self.assertEqual(self.person("Ana D\u00edaz", "--person", "Bo", "--person", "Ana Eva"), [])
        # Someone called Ana, whichever: one without a picture doesn't stand in the way.
        anas = ("Ana D\u00edaz", "Ana Eva", "Ana Nadie")
        self.assertCountEqual(self.query("--person", *anas), ["ana", "both", "eva-bo"])
        self.assertCountEqual(self.query("--person", *anas, "--person", "Bo"), ["both", "eva-bo"])
        self.assertEqual(self.query("--person", *anas, "--from", "2024-06-01"), ["eva-bo"])
        self.assertEqual(self.query("--person", *anas, "--text", "1 0 0 0", "--to", "2023-12-31"), ["ana"])
        self.assertFails("unknown_person", "query", "--person", "Bo", "--person", "Nobody", "--json")
        self.assertFails("no_face_crops", "query", "--person", "Bo", "--person", "Ana Nadie", "--json")

    def test_person_combines_with_text_likeness_and_words(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        for asset, image in (("near", b"9 1 0 0\nface 1 0 0 0"), ("far", b"1 9 0 0\nword\nface 1 0 0 0"),
                             ("else", b"1 0 0 0\nword\nface 0 1 0 0")):
            self.library.add(asset, image, media_kinds=1 << 7)
        self.build()
        code, [results] = self.run_worker("query", "--person", "Ana", "--text", "1 0 0 0", "--json")
        self.assertEqual([r["id"] for r in results], ["near", "far"])
        self.assertGreater(results[0]["score"], results[1]["score"])
        self.assertAlmostEqual(results[1]["person"], 1, places=3)
        self.assertEqual(self.person("Ana", "--like", "else"), ["near", "far"])
        code, [results] = self.run_worker("query", "--person", "Ana", "--ocr", "word", "--json")
        self.assertEqual(results, [{"source": "icloud", "id": "far", "person": results[0]["person"], "ocr": "word"}])
        code, [results] = self.run_worker("query", "--person", "Ana", "--ocr", "word", "--text", "1 0 0 0", "--json")
        self.assertEqual([sorted(r) for r in results], [["id", "ocr", "person", "score", "source"]])
        self.assertEqual(self.person("Ana", "--ocr", "nowhere"), [])

    def test_videos_and_hidden_photos_are_not_looked_at(self):
        self.add_photo("p", ANA)
        self.add_photo("video", ANA, media_kinds=1)
        self.add_photo("filed", ANA)
        self.library.sql("UPDATE masters SET item_type = 'video' WHERE master_id = 'm-filed'")
        self.add_photo("hidden", ANA, is_hidden=1)
        self.build()
        self.assertEqual(self.index("SELECT asset_id FROM face_photos"), [("p",)])
        self.assertEqual(self.status()["faces"], {"found": 1, "read": 1, "failed": 0, "waiting": 0, "needs_larger": 0, "no_image": 0})

    def test_faces_of_hidden_deleted_and_edited_photos_leave_even_when_the_build_then_fails(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        for asset in ("kept", "hidden", "deleted", "edited"):
            self.add_photo(asset, ANA)
        self.build()
        self.library.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'hidden'")
        self.library.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'deleted'")
        self.library.sql("UPDATE masters SET thumb_checksum = 'new' WHERE master_id = 'm-edited'")
        counts = self.people()["people"]
        self.assertEqual(counts, [{"id": "a", "photos": 2}])  # hidden since the build: not counted
        self.model.downloaded = lambda models: False
        self.model.fail_download = True
        self.assertFails("download_failed", "build", "--json-progress")
        del self.model.downloaded
        self.assertEqual(self.person("Ana"), ["kept"])
        self.assertEqual(self.index("SELECT COUNT(*) FROM faces"), [(1,)])
        self.library.cache_image("new", "thumb", b"1 1 0 0\n" + BO)
        self.assertEqual(self.build()["faces"]["read"], 1)
        self.assertEqual(self.person("Ana"), ["kept"])

    def test_a_larger_picture_is_preferred_and_replaces_a_thumbnail(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.add_photo("p")  # too small to see in the thumbnail
        self.add_photo("q", ANA)
        self.build()
        self.assertEqual(self.person("Ana"), ["q"])
        self.library.sql("UPDATE masters SET original_checksum = 'o' WHERE master_id = 'm-p'")
        self.library.cache_image("o", "original", b"1 1 0 0\n" + ANA)
        self.library.cache_image("icloud|q", "display", b"1 1 0 0\ndamaged")
        done = self.build()["faces"]
        self.assertEqual((done["read"], done["failed"]), (1, 1))
        self.assertEqual(sorted(self.person("Ana")), ["p", "q"])
        self.assertEqual(self.index("SELECT asset_id, rendition FROM face_photos ORDER BY asset_id"),
                         [("p", "original"), ("q", "thumb")])
        self.assertIsNone(self.build()["faces"]["provider"])  # neither again

    def test_photos_with_only_a_preview_are_listed_and_looked_at_once_they_have_a_thumbnail(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        for day, name in enumerate(("old", "new")):
            self.library.add(name, b"1 0 0 0", tier="preview", capture_epoch_ms=day)
        self.add_photo("done", ANA)
        self.library.add("nothing", None)
        self.library.add("video", b"1 0 0 0", tier="preview", media_kinds=chitra_index.VIDEO)
        self.build()
        self.assertEqual(self.larger("thumb"), ["new", "old"])
        for name in ("new", "old"):
            self.library.cache_image(f"ck-{name}", "thumb", b"1 0 0 0\n" + ANA)
        self.faces.looked_at.clear()
        done = self.build("--photo", "new")["faces"]
        self.assertEqual((done["read"], done["found"], done["waiting"], done["needs_larger"]), (1, 1, 1, 0))
        self.assertEqual((sorted(self.person("Ana")), self.larger("thumb")), (["done", "new"], []))
        # Its thumbnail may leave the cache again: it was looked at.
        self.library.sql("DELETE FROM cache_entries WHERE tier = 'thumb'")
        self.assertNotIn("new", self.larger("thumb"))

    def test_a_damaged_picture_is_tried_once_and_one_that_fails_just_now_again(self):
        self.library.add("bad", b"1 0 0 0\ndamaged")
        self.add_photo("p", ANA)
        self.patch(FakeFaceReader, "read", side_effect=chitra_index.ReadFailed)
        done = self.build()["faces"]
        self.assertEqual((done["read"], done["failed"], done["waiting"]), (0, 2, 1))
        FakeFaceReader.read.side_effect = lambda image: []
        done = self.build()["faces"]
        self.assertEqual((done["read"], done["failed"], done["waiting"]), (1, 0, 0))
        self.assertEqual(self.status()["faces"], {"found": 0, "read": 1, "failed": 1, "waiting": 0, "needs_larger": 0, "no_image": 0})

    def test_looking_stops_and_resumes(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        for i in range(4):
            self.add_photo(f"p{i}", ANA)
        self.build("--limit", "1")  # so that the reference picture is done
        for read, signum in enumerate((signal.SIGKILL, signal.SIGTERM), start=2):
            run = subprocess.run([sys.executable, Path(__file__).with_name("index_worker.py"), "build", *self.library.args],
                                 capture_output=True, env={**os.environ, "KILL_AFTER_FACES": f"{int(signum)}:1"}, timeout=60)
            self.assertEqual(run.returncode, 130 if signum == signal.SIGTERM else -signum)
            status = self.status()
            self.assertEqual((status["faces"]["read"], status["pending"]), (read, 0))
            self.assertEqual(len(self.person("Ana")), read)
        self.build()
        self.assertEqual(len(self.person("Ana")), 4)

    def test_an_index_without_faces_still_answers_and_gets_them_without_redoing_the_rest(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.library.add("p", b"1 0 0 0\nword\nface 1 0 0 0", media_kinds=1 << 7)
        self.build()
        for table in chitra_index.FACE_TABLES:
            self.index(f"DROP TABLE {table}")
        self.index("DELETE FROM meta WHERE key = 'faces'")
        self.assertEqual(self.query("--ocr", "word"), ["p"])
        self.assertFails("faces_missing", "query", "--person", "Ana", "--json")
        self.assertFails("faces_missing", "people", "--json")
        self.assertEqual(self.status()["faces"]["waiting"], 1)
        self.model.embedded.clear()
        self.ocr.read.clear()
        self.build()
        self.assertEqual((self.model.embedded, self.ocr.read), ([], []))
        self.assertEqual(self.person("Ana"), ["p"])

    def test_without_the_face_models_the_rest_is_indexed(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.add_photo("p", ANA)
        self.faces.fail_download = True
        self.assertFails("download_failed", "build", "--json-progress")
        self.assertEqual(self.query("--like", "p"), ["p"])
        self.assertFails("faces_missing", "query", "--person", "Ana", "--json")

    def test_another_face_model_looks_at_every_photo_again(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.add_photo("p", ANA)
        self.build()
        self.faces.name = "fake-faces-2"
        self.assertEqual(self.person("Ana"), [])  # its vectors can't be compared with the old ones
        self.assertEqual(self.status()["faces"]["waiting"], 1)
        self.assertEqual(self.build()["faces"]["read"], 1)
        self.assertEqual(self.person("Ana"), ["p"])

    def test_the_cpu_takes_over_when_the_gpu_fails(self):
        for i in range(3):
            self.add_photo(f"p{i}", ANA)
        chitra_index.gpu_problem.return_value = None
        read = FakeFaceReader.read

        def fail(reader, image):
            if reader.provider == "cuda" and reader.faces.looked_at:
                raise RuntimeError("out of memory")
            return read(reader, image)

        self.patch(FakeFaceReader, "read", autospec=True, side_effect=fail)
        code, lines = self.run_worker("build", "--json-progress")
        self.assertEqual((code, [e["code"] for e in lines if e["event"] == "warning"]), (0, ["gpu_runtime"]))
        self.assertEqual((lines[-1]["faces"]["provider"], lines[-1]["faces"]["read"]), ("fake", 3))


if __name__ == "__main__":
    unittest.main()
