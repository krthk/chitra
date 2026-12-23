"""The image index worker (#435) with the real model, over the CC0 pack. Not part of ctest:

    CHITRA_INDEX_MODELS=build/index-models python -m unittest discover -s tests -p test_index_model.py -v

Downloads the model (755 MB) into that folder once, and through uv the runtime: 160 MB, plus
2.4 GB with an NVIDIA GPU. Needs uv. GPU tests skip themselves on a machine without one."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from index_worker import ROOT, WORKER, Library, cc0_assets, chitra_index

MODELS = os.environ.get("CHITRA_INDEX_MODELS")

# Which photos each description must find: at least one of them first, and all of them
# within the given rank.
TEXT = {
    "a kingfisher bird": (1, {"085-kingfisher-perch"}),
    "an owl in a field": (1, {"084-golden-field-owl"}),
    "a tent under the stars": (1, {"081-desert-stargazing-tent"}),
    "a red torii gate": (1, {"025-kyoto-atago-torii"}),
    "Tower Bridge in London": (1, {"055-london-tower-bridge"}),
    "a pineapple": (1, {"090-pineapple-crown-sky"}),
    "sand dunes": (3, {"079-golden-sand-dunes"}),
    "strawberries": (5, {"086-market-strawberries", "088-fresh-berries-plate"}),
    "cherry blossoms": (8, {"016-spring-cherry-blossoms", "021-sakura-blue-sky", "022-sakura-portrait-branch",
                            "023-sakura-park-canopy", "024-spring-blossom-clusters"}),
}
# A photo and others of the same subject: at least one is its nearest neighbour.
LIKE = {
    "049-iceland-skogafoss": {"008-iceland-sunset-falls", "050-iceland-cascade-river", "051-iceland-dynjandi-falls",
                              "052-iceland-basalt-falls", "053-iceland-kirkjufellsfoss", "067-redwoods-emerald-falls"},
    "021-sakura-blue-sky": {"003-kyoto-blossoms-live", "016-spring-cherry-blossoms", "022-sakura-portrait-branch",
                            "023-sakura-park-canopy", "024-spring-blossom-clusters"},
    "056-venice-quiet-canal": {"007-venice-golden-canal", "057-venice-terracotta-canal", "058-venice-sunlit-bridge",
                               "059-venice-dusk-waterway", "060-riverside-canal-houses"},
    "091-nyc-skyline-sunset": {"092-nyc-bridge-nightfall", "094-nyc-broadway-sunlight"},
    "077-sandstone-slot-curves": {"011-antelope-canyon-beam"},
}


@unittest.skipUnless(MODELS, "set CHITRA_INDEX_MODELS to a folder for the model")
class ModelTest(unittest.TestCase):
    def worker(self, library: Library, *argv: str) -> list:
        run = subprocess.run(["uv", "run", "--script", WORKER, *argv, *library.args], stdout=subprocess.PIPE, text=True)
        self.assertEqual(run.returncode, 0, run.stdout)
        return [json.loads(line) for line in run.stdout.splitlines()]

    def check_retrieval(self, *flags: str) -> dict:
        with tempfile.TemporaryDirectory() as folder:
            library = Library(Path(folder))
            models = Path(MODELS).resolve()
            models.mkdir(parents=True, exist_ok=True)
            (library.data / "models").symlink_to(models)
            for asset in cc0_assets():
                library.add(asset["id"], (ROOT / "fixtures/cc0" / asset["file"]).read_bytes())
            done = self.worker(library, "build", "--json-progress", *flags)[-1]
            self.assertEqual((done["indexed"], done["failed"]), (100, 0))
            for text, (within, expected) in TEXT.items():
                with self.subTest(text=text):
                    ids = [r["id"] for r in self.worker(library, "query", "--json", "--text", text, "--top", "100")[0]]
                    ranks = {name: ids.index(name) + 1 for name in sorted(expected)}
                    print(f"{done['provider']}  {text!r}: {ranks}")
                    self.assertIn(ids[0], expected)
                    self.assertLessEqual(max(ranks.values()), within)
            for photo, expected in LIKE.items():
                with self.subTest(like=photo):
                    ids = [r["id"] for r in self.worker(library, "query", "--json", "--like", photo, "--top", "4")[0]]
                    print(f"{done['provider']}  like {photo}: {ids[1:]}")
                    self.assertEqual(ids[0], photo)
                    self.assertIn(ids[1], expected)
            return done

    def test_retrieval_on_the_cpu(self):
        self.assertEqual(self.check_retrieval("--cpu")["provider"], "cpu")

    @unittest.skipIf(chitra_index.gpu_problem(), "no usable NVIDIA GPU")
    def test_retrieval_on_the_gpu(self):
        self.assertEqual(self.check_retrieval()["provider"], "cuda")


if __name__ == "__main__":
    unittest.main()
