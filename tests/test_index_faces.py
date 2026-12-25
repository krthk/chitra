"""Finding faces, for photos of a named person (#446), in the image index worker, with a stand-in for the face
models. tests/test_index_model.py runs the real ones."""
import os
from pathlib import Path
import signal
import subprocess
import sys
import unittest
from unittest import mock

from index_worker import FakeFaceReader, WorkerTest, chitra_index, vector

ANA, BO, EVA = b"face 1 0 0 0", b"face 0 1 0 0", b"face 0 0 1 0"


class FacesTest(WorkerTest):
    def add_photo(self, asset: str, *faces: bytes, **columns) -> None:
        self.library.add(asset, b"\n".join([b"1 1 0 0", *faces]), **columns)

    def test_faces_and_the_reference_pictures_of_people_are_kept(self):
        self.library.add_person("a", "Ana Díaz", b"1 1 1 1\n" + ANA, b"1 1 1 1\n" + EVA, b"1 1 1 1", None)
        self.library.add_person("b", "Bo", b"1 1 1 1\n" + BO)
        self.add_photo("alone", ANA)
        self.add_photo("both", BO, ANA, b"face 3 1 0 0")
        self.add_photo("nobody")
        done = self.build()["faces"]
        self.assertEqual((done["read"], done["found"], done["failed"], done["waiting"]), (3, 4, 0, 0))
        self.assertEqual((self.with_face(ANA), self.with_face(BO), self.with_face(EVA)), (["alone", "both"], ["both"], []))
        self.assertEqual(self.crops(), {"a-0": vector("1 0 0 0"), "a-1": vector("0 0 1 0"), "a-2": None, "b-0": vector("0 1 0 0")})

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
                self.assertEqual((self.crops(), self.status()["faces"]["crops"]), ({}, 1))
                self.build()
                self.assertEqual((self.crops(), self.status()["faces"]["crops"]), ({"a-0": vector("1 0 0 0")}, 0))
                self.library.write_crop("a-0", b"1 1 1 1 \n" + ANA)  # another version, for the next round

    def test_a_catalog_from_before_people_has_none(self):
        self.add_photo("p", ANA)
        self.library.sql("DROP TABLE people")
        self.library.sql("DROP TABLE face_crops")
        self.assertEqual(self.build()["faces"]["found"], 1)
        self.assertEqual((self.with_face(ANA), self.status()["faces"]["crops"]), (["p"], 0))

    def test_what_is_left_counts_photos_of_an_older_model_and_those_with_only_a_preview(self):
        for i in range(3):
            self.add_photo(f"p{i}", ANA)
        self.library.add("small", b"1 0 0 0\n" + ANA, tier="preview")
        self.library.add("none", None)
        self.build()
        self.assertEqual(self.status()["faces"], {"found": 3, "read": 3, "failed": 0, "crops": 0, "waiting": 1, "needs_larger": 1, "no_image": 1})
        self.faces.name = "fake-faces-2"
        done = self.build("--limit", "1")["faces"]
        self.assertEqual((done["read"], done["waiting"], done["needs_larger"]), (1, 3, 1))
        self.assertEqual(self.status()["faces"], {"found": 1, "read": 1, "failed": 0, "crops": 0, "waiting": 3, "needs_larger": 1, "no_image": 1})

    def test_status_counts_the_faces_of_the_photos_it_counts(self):
        for asset in ("kept", "hidden", "deleted", "edited"):
            self.add_photo(asset, ANA, BO)
        self.build()
        self.library.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'hidden'")
        self.library.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'deleted'")
        self.library.sql("UPDATE masters SET thumb_checksum = 'new' WHERE master_id = 'm-edited'")
        self.assertEqual(self.status()["faces"], {"found": 2, "read": 1, "failed": 0, "crops": 0, "waiting": 0, "needs_larger": 0, "no_image": 1})

    def test_only_pictures_of_people_with_a_name_count(self):
        def crops() -> list[str]:
            return chitra_index.reference_crops(self.library.catalog)

        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA, None)
        self.library.add_person("old", "", b"1 1 1 1\n" + BO, merged_into="older")
        self.library.add_person("older", "", merged_into="a")
        self.library.add_person("n", "", b"1 1 1 1\n" + BO)
        self.library.add_person("into", "Annie", b"1 1 1 1\n" + BO, merged_into="n")  # who has none
        self.library.add_person("cat", "Tom", b"1 1 1 1\n" + BO)
        self.library.sql("UPDATE people SET detection_type = 3 WHERE person_id = 'cat'")
        self.library.sql("INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES ('icloud', 'x', 'gone', 1)")
        self.assertEqual(crops(), ["a-0", "old-0"])
        self.library.sql("DELETE FROM people")  # merged in a circle: that counts as not at all
        self.library.sql("INSERT INTO people (source_id, person_id, display_name, merge_target) VALUES "
                         "('icloud', 'a', 'Ana', 'n'), ('icloud', 'n', '', 'a'), ('icloud', 'old', 'Cy', 'a')")
        self.assertEqual(crops(), ["a-0", "old-0"])

    def test_the_next_build_looks_at_a_new_picture_or_name(self):
        self.library.add_person("a", "", b"1 1 1 1\n" + ANA)
        self.add_photo("p1", ANA)
        self.build()
        self.assertEqual((self.crops(), self.status()["faces"]["crops"]), ({}, 0))
        self.library.sql("UPDATE people SET full_name = 'Ana'")
        self.assertEqual(self.status()["faces"]["crops"], 1)
        self.faces.looked_at.clear()
        self.build()
        self.assertEqual(self.crops(), {"a-0": vector("1 0 0 0")})
        self.assertEqual(self.faces.looked_at, ["1 1 1 1\nface 1 0 0 0"])  # the crop, and no photo
        self.assertEqual(self.status()["faces"]["crops"], 0)
        self.library.write_crop("a-0", b"9 9 9 9 \n" + BO)
        self.assertEqual(self.status()["faces"]["crops"], 1)
        self.build()
        self.assertEqual((self.crops(), self.status()["faces"]["crops"]), ({"a-0": vector("0 1 0 0")}, 0))
        # One that leaves the cache is still known.
        (self.library.cache / chitra_index.crop_file(self.library.cache, "a-0").path).unlink()
        self.assertEqual(self.status()["faces"]["crops"], 0)
        self.build()
        self.assertEqual(self.crops(), {"a-0": vector("0 1 0 0")})

    def dates(self) -> tuple[dict, dict]:
        """Of the reference pictures, and of the photos."""
        return dict(self.index("SELECT crop_id, capture_ms FROM crop_dates")), \
            dict(self.index("SELECT p.asset_id, d.capture_ms FROM photo_dates d JOIN face_photos p ON p.id = d.photo"))

    def test_a_reference_picture_is_from_when_the_faces_most_like_it_are(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA, b"1 1 1 1\n" + EVA, b"1 1 1 1")
        self.library.add_person("b", "Bo", b"1 1 1 1\n" + BO)
        # From the most like Ana down; the last of these is the sixth. Of Bo there is one that is hardly like him.
        for n, (captured, other) in enumerate(((500, 0), (100, 0.1), (400, 0.2), (200, 0.3), (900, 0.4), (90000, 0.5))):
            self.add_photo(f"ana{n}", f"face 1 0 0 {other}".encode(), capture_epoch_ms=captured)
        self.add_photo("undated", ANA, ANA, ANA)
        self.add_photo("bo", b"face 0 0.59 0 0.807", capture_epoch_ms=700)
        self.build()
        crops, photos = self.dates()
        self.assertEqual(crops, {"a-0": 400, "a-1": None, "a-2": None, "b-0": None})
        self.assertEqual(photos, {"ana0": 500, "ana1": 100, "ana2": 400, "ana3": 200, "ana4": 900, "ana5": 90000, "bo": 700})
        # Whatever changes the answer, the next build notices, without looking at any picture again.
        self.faces.looked_at.clear()
        self.library.sql("UPDATE assets SET capture_epoch_ms = 0 WHERE asset_id = 'ana4'")
        self.library.sql("UPDATE assets SET capture_epoch_ms = 450 WHERE asset_id = 'ana2'")
        self.library.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id IN ('ana1', 'ana5')")
        self.build()
        self.assertEqual(self.faces.looked_at, [])
        self.assertEqual(self.dates(), (crops | {"a-0": 450}, {"ana0": 500, "ana2": 450, "ana3": 200, "bo": 700}))

    def test_faces_are_compared_in_parts(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        for n, captured in enumerate((100, 200, 300, 900, 800)):
            self.add_photo(f"p{n}", ANA, capture_epoch_ms=captured)
        self.patch(chitra_index, "FACES_AT_ONCE", new=2)
        self.build()
        self.assertEqual(self.dates()[0], {"a-0": 300})

    def test_an_index_from_before_gets_dates_from_a_build_the_app_starts(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA, b"1 1 1 1")
        self.add_photo("p", ANA, capture_epoch_ms=500)
        self.build()
        self.index("DROP TABLE crop_dates")
        self.index("DROP TABLE photo_dates")
        self.assertEqual(self.status()["faces"]["crops"], 2)  # why the app starts one
        self.faces.looked_at.clear()
        self.build()
        self.assertEqual(self.faces.looked_at, [])
        self.assertEqual((self.dates(), self.status()["faces"]["crops"]), (({"a-0": 500, "a-1": None}, {"p": 500}), 0))
        # The date of a picture that iCloud replaced says nothing about the new one, if the build ends before it has another.
        self.library.write_crop("a-0", b"9 9 9 9 \n" + BO)
        with mock.patch.object(chitra_index, "date_crops", side_effect=chitra_index.Cancelled):
            self.assertFails("cancelled", "build", "--json-progress")
        self.assertEqual((self.dates()[0], self.status()["faces"]["crops"]), ({"a-1": None}, 1))

    def test_a_photo_does_not_get_the_date_of_one_that_left(self):
        """Its place in the index can be the same."""
        self.add_photo("old", ANA, capture_epoch_ms=500)
        self.build()
        self.library.sql("UPDATE assets SET is_deleted = 1")
        self.add_photo("new", ANA)
        with mock.patch.object(chitra_index, "date_crops", side_effect=chitra_index.Cancelled):
            self.assertFails("cancelled", "build", "--json-progress")
        self.assertEqual((self.with_face(ANA), self.dates()[1]), (["new"], {}))

    def test_status_counts_reference_pictures_without_an_index(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA, None)
        self.assertEqual(self.status()["faces"]["crops"], 1)

    def test_reference_pictures_of_people_no_longer_named_leave_the_index(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.library.add_person("b", "", b"1 1 1 1\n" + BO)
        self.build()
        self.assertEqual(self.index("SELECT crop_id FROM face_crops"), [("a-0",)])
        self.library.sql("DELETE FROM people")
        self.build()
        self.assertEqual(self.index("SELECT crop_id FROM face_crops"), [])

    def test_a_reference_picture_without_a_face_is_looked_at_once(self):
        self.library.add_person("a", "Ana", None)
        self.library.write_crop("a-0", b"1 1 1 1\n" + ANA)  # of the version before, perhaps of someone else
        self.library.add_person("b", "Bo", b"1 1 1 1")
        self.library.add_person("d", "Di", b"damaged")
        self.build()
        self.assertEqual((self.crops(), self.status()["faces"]["crops"]), ({"b-0": None, "d-0": None}, 0))

    def test_videos_and_hidden_photos_are_not_looked_at(self):
        self.add_photo("p", ANA)
        self.add_photo("video", ANA, media_kinds=1)
        self.add_photo("filed", ANA)
        self.library.sql("UPDATE masters SET item_type = 'video' WHERE master_id = 'm-filed'")
        self.add_photo("hidden", ANA, is_hidden=1)
        self.build()
        self.assertEqual(self.index("SELECT asset_id FROM face_photos"), [("p",)])
        self.assertEqual(self.status()["faces"], {"found": 1, "read": 1, "failed": 0, "crops": 0, "waiting": 0, "needs_larger": 0, "no_image": 0})

    def test_faces_of_hidden_deleted_and_edited_photos_leave_even_when_the_build_then_fails(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        for asset in ("kept", "hidden", "deleted", "edited"):
            self.add_photo(asset, ANA)
        self.build()
        self.library.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'hidden'")
        self.library.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'deleted'")
        self.library.sql("UPDATE masters SET thumb_checksum = 'new' WHERE master_id = 'm-edited'")
        self.model.downloaded = lambda models: False
        self.model.fail_download = True
        self.assertFails("download_failed", "build", "--json-progress")
        del self.model.downloaded
        self.assertEqual(self.with_face(ANA), ["kept"])
        self.assertEqual(self.index("SELECT COUNT(*) FROM faces"), [(1,)])
        self.library.cache_image("new", "thumb", b"1 1 0 0\n" + BO)
        self.assertEqual(self.build()["faces"]["read"], 1)
        self.assertEqual(self.with_face(ANA), ["kept"])

    def test_a_larger_picture_is_preferred_and_replaces_a_thumbnail(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.add_photo("p")  # too small to see in the thumbnail
        self.add_photo("q", ANA)
        self.build()
        self.assertEqual(self.with_face(ANA), ["q"])
        self.library.sql("UPDATE masters SET original_checksum = 'o' WHERE master_id = 'm-p'")
        self.library.cache_image("o", "original", b"1 1 0 0\n" + ANA)
        self.library.cache_image("icloud|q", "display", b"1 1 0 0\ndamaged")
        done = self.build()["faces"]
        self.assertEqual((done["read"], done["failed"]), (1, 1))
        self.assertEqual(self.with_face(ANA), ["p", "q"])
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
        self.assertEqual((self.with_face(ANA), self.larger("thumb")), (["done", "new"], []))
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
        self.assertEqual(self.status()["faces"], {"found": 0, "read": 1, "failed": 1, "crops": 0, "waiting": 0, "needs_larger": 0, "no_image": 0})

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
            self.assertEqual(len(self.with_face(ANA)), read)
        self.build()
        self.assertEqual(len(self.with_face(ANA)), 4)

    def test_an_index_without_faces_gets_them_without_redoing_the_rest(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.library.add("p", b"1 0 0 0\nword\nface 1 0 0 0", media_kinds=1 << 7)
        self.build()
        for table in chitra_index.FACE_TABLES:
            self.index(f"DROP TABLE {table}")
        self.index("DELETE FROM meta WHERE key = 'faces'")
        self.assertFails("faces_missing", "larger", "thumb", "--json")
        self.assertEqual(self.status()["faces"]["waiting"], 1)
        self.model.embedded.clear()
        self.ocr.read.clear()
        self.build()
        self.assertEqual((self.model.embedded, self.ocr.read), ([], []))
        self.assertEqual(self.with_face(ANA), ["p"])

    def test_without_the_face_models_the_rest_is_indexed(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.add_photo("p", ANA)
        self.faces.fail_download = True
        self.assertFails("download_failed", "build", "--json-progress")
        self.assertEqual(self.library.indexed(), {"p"})
        self.assertFails("faces_missing", "larger", "thumb", "--json")

    def test_another_face_model_looks_at_every_photo_again(self):
        self.library.add_person("a", "Ana", b"1 1 1 1\n" + ANA)
        self.add_photo("p", ANA)
        self.build()
        self.faces.name = "fake-faces-2"
        self.assertEqual(self.with_face(ANA), [])  # its vectors can't be compared with the old ones
        self.assertEqual(self.status()["faces"]["waiting"], 1)
        self.assertEqual(self.build()["faces"]["read"], 1)
        self.assertEqual(self.with_face(ANA), ["p"])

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
