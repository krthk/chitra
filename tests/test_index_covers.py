"""Cover scores (#843) in the image index worker, with stand-ins for the models. It needs numpy."""
from base64 import b85encode
from contextlib import closing
import sqlite3
import struct
import unittest
from unittest import mock

from index_worker import HAS_NUMPY, FakeModel, WorkerTest, chitra_index

# The face_photos of an index from before cover scores, to the byte: the text sqlite_schema holds is compared.
OLD_FACE_PHOTOS = """CREATE TABLE face_photos (id INTEGER PRIMARY KEY, source_id TEXT NOT NULL, asset_id TEXT NOT NULL,
    state TEXT NOT NULL, image_key INTEGER NOT NULL, model TEXT NOT NULL, rendition TEXT, medium_key TEXT,
    width INTEGER, height INTEGER, bad_medium TEXT, UNIQUE (source_id, asset_id))"""
# What Siglip2.cover_directions were made with. If this fails, the model changed: run
# tools/index/cover_directions.py, measure the cover_* numbers again, then change this.
MADE_WITH = ("siglip2-base-patch16-384", "99f5d40afb5331b81eecee4bb02c360fbb9cdf8a",
             "8ee87a1e594525050f45b5c82a56ef7bdfe328d421dc696b8d28583171954d0c",
             "70fc4406fb2972672aacfc9e32855ff676fda25c031b9c99429746d53a438cfa")


def direction(*values: int) -> str:
    return b85encode(struct.pack("4b", *values)).decode()


class CoverModel(FakeModel):
    """Vectors are "<good> <scenery> <undressed> <text>". look is 150 times the first, place 1200 times the most
    of the second and, for two of its three directions, the first's opposite."""
    cover_directions = (direction(127, 0, 0, 0), direction(-127, 0, 0, 0), direction(-127, 0, 0, 0),
                        direction(0, 127, 0, 0), direction(0, 0, 127, 0))
    cover_look, cover_place, cover_undressed = (0.0, 0.5), (0.0, 0.125), 0.5


class DirectionsTest(unittest.TestCase):
    def test_they_are_of_the_model_that_is_used(self):
        model = chitra_index.Siglip2()
        self.assertEqual((model.name, model.revision, model.vision.sha256, model.text.sha256), MADE_WITH)


@unittest.skipUnless(HAS_NUMPY, "scoring needs numpy")
class CoversTest(WorkerTest):
    def setUp(self):
        super().setUp()
        self.model = CoverModel()

    def add(self, asset: str, vector: str, *lines: str, **columns) -> None:
        self.library.add(asset, "\n".join([vector, *lines]).encode(), **columns)

    def scores(self, columns="look") -> dict:
        return {asset: row[0] if len(row) == 1 else tuple(row)
                for asset, *row in self.index(f"SELECT asset_id, {columns} FROM face_photos")}

    def test_screenshots_text_and_undressed_lose(self):
        self.add("plain", "1 0 0 0")
        self.add("receipt", "1 0 0 3")
        self.add("screenshot", "1 0 0 0", media_kinds=chitra_index.SCREENSHOT)
        self.add("undressed", "1 0 1 0")
        self.add("nearly", "2 0 1 0")
        self.add("both", "1 0 1 0", media_kinds=chitra_index.SCREENSHOT)
        self.build()
        self.assertEqual(self.scores(), {"plain": 150, "receipt": 47 - 600, "screenshot": 150 - 600,
                                         "undressed": 106 - 3000, "nearly": 134, "both": 106 - 600 - 3000})

    def test_words_read_in_a_photo_that_does_not_look_like_text_cost_nothing(self):
        self.add("shirt", "1 0 0 0", "Marathon 2019")
        self.build()
        self.assertEqual((self.with_word("marathon"), self.scores()), (["shirt"], {"shirt": 150}))
        self.index("DELETE FROM meta WHERE key = 'covers'")  # scored again, now that it was read
        self.build()
        self.assertEqual(self.scores(), {"shirt": 150})

    def test_a_photo_that_icloud_later_calls_a_screenshot_is_scored_again(self):
        self.add("p", "1 0 0 0")
        self.build()
        self.library.sql("UPDATE assets SET media_kinds = ?", chitra_index.SCREENSHOT)
        self.build()
        self.assertEqual(self.scores(), {"p": -450})

    def test_place_goes_by_the_most_of_the_three_and_is_bounded(self):
        self.add("some", "4 1 0 0")
        self.add("much", "0 1 0 0")
        self.add("opposite", "-4 -1 0 0")
        self.add("against", "1 -1 0 0")
        self.build()
        self.assertEqual(self.scores("place"), {"some": 291, "much": 600, "opposite": 600, "against": -600})

    def test_focus_is_the_centre_of_the_main_faces_in_percent(self):
        size, face = "size 200 100", "face 1 0 0 0"
        self.add("one", "1 0 0 0", size, f"{face} @ 150 10")
        self.add("two", "1 0 0 0", size, f"{face} @ 10 20", f"{face} @ 170 60")
        self.add("behind", "1 0 0 0", size, face, f"{face} @ 150 80")  # 50x60 at (2, 0), and one a sixth as high
        self.add("outside", "1 0 0 0", size, f"{face} @ 300 10")
        self.add("none", "1 0 0 0", size)
        self.build()
        self.assertEqual(self.scores("focus_x, focus_y"),
                         {"one": (78, 15), "two": (48, 45), "behind": (14, 30), "outside": (100, 15), "none": (None, None)})

    def test_a_photo_embedded_again_is_scored_again(self):
        self.add("p", "1 0 0 0")
        self.build()
        self.index("UPDATE embeddings SET rendition = 'preview'")  # so the thumbnail is embedded once more
        next(self.library.cache.glob("thumbs/*")).write_text("-1 0 0 0")
        self.faces.looked_at.clear()
        self.assertEqual(self.build()["sharpened"], 1)
        self.assertEqual((self.faces.looked_at, self.scores()), ([], {"p": -150}))

    def test_a_photo_looked_at_for_faces_again_is_scored_again(self):
        self.add("p", "1 0 0 0", "size 200 100", "face 1 0 0 0 @ 150 10")
        self.build()
        next(self.library.cache.glob("thumbs/*")).write_text("1 0 0 0\nsize 200 100\nface 1 0 0 0 @ 10 10")
        self.faces.name = "fake-faces-2"
        self.build()
        self.assertEqual(self.scores("focus_x, focus_y"), {"p": (8, 15)})

    def test_a_first_scoring_that_is_stopped_stays_due(self):
        self.add("a", "1 0 0 0")
        self.add("b", "1 0 0 0")
        self.build()
        self.index("DELETE FROM meta WHERE key = 'covers'")
        self.index("CREATE TRIGGER stop BEFORE UPDATE OF look ON face_photos WHEN new.look IS NOT NULL AND new.asset_id = "
                   "(SELECT asset_id FROM face_photos ORDER BY id DESC LIMIT 1) BEGIN SELECT RAISE(ABORT, 'stopped'); END")
        with (closing(chitra_index.Index(self.library.data / "index.db", self.model).open_for_build()) as db,
              mock.patch.object(chitra_index, "COVER_CHUNK", 1), self.assertRaises(sqlite3.Error)):
            chitra_index.score_covers(db, self.model, [], set())
        self.assertEqual(sorted(self.scores().values(), key=str), [150, None])
        self.assertIs(self.status()["covers_due"], True)
        self.index("DROP TRIGGER stop")
        self.build()
        self.assertEqual((self.scores(), self.status()["covers_due"]), ({"a": 150, "b": 150}, False))

    def test_photos_that_a_stopped_build_left_are_due(self):
        self.add("a", "1 0 0 0")
        self.build()
        self.assertIs(self.status()["covers_due"], False)
        self.add("b", "1 0 0 0")
        with mock.patch.object(chitra_index, "score_covers"):  # stopped before it
            self.build()
        self.assertEqual(self.scores(), {"a": 150, "b": None})
        self.assertIs(self.status()["covers_due"], True)
        self.build()
        self.assertEqual((self.scores(), self.status()["covers_due"]), ({"a": 150, "b": 150}, False))

    def test_a_build_of_some_photos_scores_only_those(self):
        for asset in ("a", "b"):
            self.add(asset, "1 0 0 0")
        self.build()
        self.index("UPDATE face_photos SET look = NULL")
        self.build("--photo", "a")
        self.assertEqual(self.scores(), {"a": 150, "b": None})

    def test_a_build_of_some_photos_leaves_a_changed_rule_to_a_build_of_all(self):
        for asset in ("a", "b"):
            self.add(asset, "1 0 0 0")
        self.build()
        rule = self.index("SELECT value FROM meta WHERE key = 'covers'")
        self.model.cover_look = (0.0, 0.25)
        self.index("UPDATE face_photos SET look = NULL WHERE asset_id = 'a'")
        self.build("--photo", "a")
        self.assertEqual((self.scores(), self.index("SELECT value FROM meta WHERE key = 'covers'")),
                         ({"a": None, "b": 150}, rule))
        self.build()
        self.assertEqual(self.scores(), {"a": 300, "b": 300})

    def test_scoring_again_loads_no_text_model(self):
        self.add("a", "1 0 0 0")
        self.build()
        self.model.cover_look = (0.0, 0.25)
        with mock.patch.object(self.model, "text_embedder", side_effect=AssertionError("loaded")):
            self.build()
        self.assertEqual(self.scores(), {"a": 300})

    def test_all_are_scored_when_there_are_more_than_a_chunk(self):
        for n in range(5):
            self.add(f"p{n}", "1 0 0 0")
        with mock.patch.object(chitra_index, "COVER_CHUNK", 2):
            self.build()
        self.assertEqual(self.scores(), {f"p{n}": 150 for n in range(5)})

    def test_a_model_without_directions_scores_nothing(self):
        self.model = FakeModel()
        self.add("a", "1 0 0 0")
        self.build()
        self.assertEqual(self.scores(), {"a": None})

    def test_an_index_from_before_keeps_every_row_and_gains_scores(self):
        self.add("a", "1 0 0 0", "size 200 100", "face 1 0 0 0 @ 150 10")
        self.add("b", "0 1 0 0")
        self.build()
        old = "id, source_id, asset_id, state, image_key, model, rendition, medium_key, width, height, bad_medium"
        rows = self.index(f"SELECT {old} FROM face_photos ORDER BY id")
        self.index("DROP TABLE face_photos")
        self.index(OLD_FACE_PHOTOS)
        for row in rows:
            self.index(f"INSERT INTO face_photos VALUES ({', '.join('?' * len(row))})", *row)
        self.index("DELETE FROM meta WHERE key = 'covers'")
        self.index("INSERT INTO face_names SELECT photo, n, 'ana', 0.9 FROM faces")

        def kept():
            return (self.index(f"SELECT {old} FROM face_photos ORDER BY id"), self.index("SELECT * FROM faces"),
                    self.index("SELECT * FROM face_names"))

        before = kept()
        self.assertEqual((len(before[0]), len(before[1]), len(before[2])), (2, 1, 1))
        self.assertIs(self.status()["covers_due"], True)  # so the app builds once after an update
        self.faces.looked_at.clear()
        self.build()
        self.assertEqual((kept(), self.faces.looked_at), (before, []))
        self.assertIs(self.status()["covers_due"], False)
        self.assertEqual(self.scores("look, place, focus_x, focus_y"),
                         {"a": (150, 0, 78, 15), "b": (0, 600, None, None)})

        def everything():
            return (self.index("PRAGMA schema_version"), self.index("SELECT * FROM face_photos ORDER BY id"), kept())

        before = everything()
        chitra_index.Index(self.library.data / "index.db", self.model).open_for_build().close()
        self.assertEqual(everything(), before)


if __name__ == "__main__":
    unittest.main()
