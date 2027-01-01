"""The image index worker (#435, #445, #446) with the real models, over the CC0 pack, rendered text
and painted portraits.
Not part of ctest:

    CHITRA_INDEX_MODELS=build/index-models python -m unittest discover -s tests -p test_index_model.py -v

Downloads the models (795 MB) into that folder once, and through uv the runtime: 160 MB, plus
2.4 GB with an NVIDIA GPU. Needs uv. GPU tests skip themselves on a machine without one.

The reader's test (#994) never downloads its 4.3 GB. It runs only when CHITRA_READER_WEIGHTS is a folder with model.safetensors
and tokenizer.json of Reader.revision from Hugging Face, which it only reads, and takes 2.3 GB in CHITRA_INDEX_MODELS while it
runs:

    CHITRA_INDEX_MODELS=build/index-models CHITRA_READER_WEIGHTS=<folder> systemd-run --user --scope -p MemoryMax=12G \\
        -p MemorySwapMax=0 python -m unittest discover -s tests -p test_index_model.py -k ReaderModelTest -v"""
from base64 import b64decode
import contextlib
import json
import os
import re
from pathlib import Path
import sqlite3
import struct
import subprocess
import tempfile
import unittest

from index_worker import ROOT, WORKER, Library, cc0_assets, chitra_index

MODELS = os.environ.get("CHITRA_INDEX_MODELS")
READER_WEIGHTS = os.environ.get("CHITRA_READER_WEIGHTS")

# Questions for the reader: photos that fit, and some that plainly don't.
READER = {
    "a waterfall": ({"049-iceland-skogafoss", "051-iceland-dynjandi-falls"}, {"085-kingfisher-perch", "090-pineapple-crown-sky"}),
    "a kingfisher bird": ({"085-kingfisher-perch"}, {"055-london-tower-bridge", "088-fresh-berries-plate"}),
    "Tower Bridge in London": ({"055-london-tower-bridge"}, {"079-golden-sand-dunes", "086-market-strawberries"}),
    "a pineapple": ({"090-pineapple-crown-sky"}, {"049-iceland-skogafoss", "084-golden-field-owl"}),
    "strawberries": ({"086-market-strawberries"}, {"055-london-tower-bridge", "085-kingfisher-perch"}),
    "an owl in a field": ({"084-golden-field-owl"}, {"056-venice-quiet-canal", "090-pineapple-crown-sky"}),
}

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


# Rendered by RENDER as a white page. The words to find later are in the middle of the text.
PAGES = {
    "receipt": "GREEN MARKET\n12 Harbour Street\nTomatoes 1.2 kg    3.48\nOlive oil 750 ml    8.95\nTOTAL    30.66\nThank you",
    "letter": "Dear Marta,\nYour lease agreement will be renewed\nfor a further twelve months, starting\n"
              "on the first of April.\nYours sincerely",
    "sign": "Rue de Rivoli\nEXIT 24",
}
RENDER = """
import json, sys
from PIL import Image, ImageDraw, ImageFont
for path, (text, height) in json.load(sys.stdin).items():
    for size, name in ((2048, path + ".medium.jpg"), (480, path + ".thumb.jpg")):
        image = Image.new("RGB", (1536, 2048), "white")
        ImageDraw.Draw(image).multiline_text((120, 300), text, "black", ImageFont.load_default(height), spacing=height * 0.7)
        image.thumbnail((size, size))
        image.save(name, quality=80)
"""


# A word so small on a photo that it isn't chosen for its text: 0.043 of the 0.068 that takes, with either provider.
ON_A_PHOTO = """
import sys
from PIL import Image, ImageDraw, ImageFont
image = Image.open(sys.argv[1]).convert("RGB")
size = image.height // 24
ImageDraw.Draw(image).text((image.width // 12, image.height * 3 // 4), "MARATHON", "white", ImageFont.load_default(size),
                           stroke_width=size // 12, stroke_fill="black")
image.thumbnail((480, 480))
image.save(sys.argv[2], quality=85)
"""

LOAD_ORIGINAL = """
import json, os, resource, sys, tempfile
sys.path.insert(0, sys.argv[1])
import numpy
from PIL import Image, ImageOps
import chitra_index
with tempfile.TemporaryDirectory() as folder:
    path = folder + "/original.jpg"
    if os.fork() == 0:  # so that making it doesn't count
        exif = Image.Exif()
        exif[0x0112] = 6
        Image.new("RGB", (8000, 6000), "white").save(path, exif=exif)
        os._exit(0)
    os.wait()
    before = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    image = chitra_index.TextReader.load(path)
    print(json.dumps([image.shape, resource.getrusage(resource.RUSAGE_SELF).ru_maxrss - before]))
"""

PLAIN_TEXTS = """
import json, sys
from base64 import b64encode
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import numpy, onnxruntime, sentencepiece
import chitra_index
model, models = chitra_index.Siglip2(), Path(sys.argv[2])
if not model.downloaded(models):
    model.download(models, lambda event: None)
tokenizer = sentencepiece.SentencePieceProcessor(model_file=str(model.path(models, model.tokenizer)))
options = onnxruntime.SessionOptions()
options.graph_optimization_level = onnxruntime.GraphOptimizationLevel.ORT_DISABLE_ALL
session = onnxruntime.InferenceSession(model.path(models, model.text), options, providers=["CPUExecutionProvider"])
for text in json.load(sys.stdin):
    tokens = [*tokenizer.encode(text.lower())[:63], 1]
    ids = numpy.array([tokens + [0] * (64 - len(tokens))], dtype=numpy.int64)
    [vector] = chitra_index.pack(session.run(["pooler_output"], {"input_ids": ids})[0])
    print(b64encode(vector).decode())
"""

COUNT_FACES = """
import json, sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import cv2
import chitra_index
faces, models = chitra_index.Faces(), Path(sys.argv[2])
if not faces.downloaded(models):
    faces.download(models, lambda event: None)
reader, counts = faces.reader(models, False), {}
for path in sys.argv[3:]:
    image = reader.load(path)
    large = cv2.resize(image, None, fx=4, fy=4, interpolation=cv2.INTER_CUBIC)
    counts[Path(path).name] = [len(reader.read(image)), len(reader.read(large))]
print(json.dumps(counts))
"""

COVER_DIRECTIONS = """
import sys
from base64 import b85decode
from pathlib import Path
sys.path[:0] = sys.argv[1:3]
import numpy
import cover_directions
model, models = cover_directions.chitra_index.Siglip2(), Path(sys.argv[3])
if not model.downloaded(models):
    model.download(models, lambda event: None)
for made, kept in zip(cover_directions.directions(model, models), model.cover_directions, strict=True):
    a, b = (numpy.frombuffer(x, numpy.int8).astype(float) for x in (made, b85decode(kept)))
    print(a @ b / numpy.linalg.norm(a) / numpy.linalg.norm(b))
"""


def rows(library: Library, sql: str, *values) -> list[tuple]:
    with contextlib.closing(sqlite3.connect(library.data / "index.db")) as db:
        return db.execute(sql, values).fetchall()


def alike(a: bytes, b: bytes) -> float:
    return sum(x * y for (x,), (y,) in zip(struct.iter_unpack("<e", a), struct.iter_unpack("<e", b), strict=True))


# What the app does with the index (src/indexreader.cpp), in the plainest way.
def ranked(library: Library, wanted: bytes) -> list[str]:
    scores = {asset: alike(wanted, vector) for asset, vector in rows(library, "SELECT asset_id, vector FROM embeddings")}
    return sorted(scores, key=scores.get, reverse=True)


def people(library: Library) -> dict[str, dict[str, float]]:
    """Of each reference picture, the photos with a face more like it than any other, and how alike that is."""
    [threshold] = re.findall(r'kFaceModel = "\S+ \d+ ([\d.]+)"', (ROOT / "src/indexreader.cpp").read_text())
    crops = rows(library, "SELECT crop_id, vector FROM face_crops WHERE vector IS NOT NULL")
    found: dict[str, dict[str, float]] = {crop: {} for crop, _ in crops}
    for photo, face in rows(library, "SELECT p.asset_id, f.vector FROM faces f JOIN face_photos p ON p.id = f.photo"):
        score, crop = max((alike(face, vector), crop) for crop, vector in crops)
        if score >= float(threshold):
            found[crop][photo] = max(score, found[crop].get(photo, 0))
    return found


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
                    ids = ranked(library, b64decode(self.worker(library, "embed", "--json", "--text", text)[0]["vector"]))
                    ranks = {name: ids.index(name) + 1 for name in sorted(expected)}
                    print(f"{done['provider']}  {text!r}: {ranks}")
                    self.assertIn(ids[0], expected)
                    self.assertLessEqual(max(ranks.values()), within)
            for photo, expected in LIKE.items():
                with self.subTest(like=photo):
                    ids = ranked(library, rows(library, "SELECT vector FROM embeddings WHERE asset_id = ?", photo)[0][0])[:4]
                    print(f"{done['provider']}  like {photo}: {ids[1:]}")
                    self.assertEqual(ids[0], photo)
                    self.assertIn(ids[1], expected)
            return done

    def check_text(self, *flags: str) -> None:
        with tempfile.TemporaryDirectory() as folder:
            library = Library(Path(folder))
            models = Path(MODELS).resolve()
            models.mkdir(parents=True, exist_ok=True)
            (library.data / "models").symlink_to(models)
            subprocess.run(["uv", "run", "--isolated", "--no-project", "--with", "pillow==13.0.0", "python", "-c", RENDER],
                           input=json.dumps({f"{folder}/{name}": (text, 56) for name, text in PAGES.items()}), text=True, check=True)
            for name in PAGES:
                library.add(name, Path(folder, f"{name}.thumb.jpg").read_bytes())
            for asset in cc0_assets()[:20]:
                library.add(asset["id"], (ROOT / "fixtures/cc0" / asset["file"]).read_bytes())
            subprocess.run(["uv", "run", "--isolated", "--no-project", "--with", "pillow==13.0.0", "python", "-c", ON_A_PHOTO,
                            ROOT / "fixtures/cc0/085-kingfisher-perch.jpg", f"{folder}/runner.jpg"], check=True)
            library.add("runner", Path(folder, "runner.jpg").read_bytes())
            words = {name: re.findall(r"\w+", text) for name, text in PAGES.items()}
            for rendition in ("thumb", "medium"):
                done = self.worker(library, "build", "--json-progress", *flags)[-1]["text"]
                self.assertEqual((done["provider"], done["failed"], done["waiting"]), ("cpu" if flags else "cuda", 0, 0))
                # First every photo, those that don't look like text last; then only the pages that have a larger image now.
                self.assertEqual((done["read"], done["skipped"]), (len(PAGES) + (21 if rendition == "thumb" else 0), 0))
                self.assertEqual(rows(library, "SELECT state FROM ocr WHERE asset_id = 'runner'"), [("skipped",)])  # not chosen
                for page, [read] in ((name, self.worker(library, "text", "--json", name)[0]) for name in PAGES):
                    with self.subTest(page=page, rendition=rendition):
                        print(f"{done['provider']}  {page} from its {rendition}: {read['text']!r}")
                        self.assertEqual(read["rendition"], rendition)
                        self.assertEqual(re.findall(r"\w+", read["text"]), words[page])
                for query, page in {"total harbour": "receipt", '"lease agreement"': "letter", "rivoli": "sign", "marathon": "runner"}.items():
                    with self.subTest(query=query, rendition=rendition):
                        match = " AND ".join([query] if query.startswith('"') else [f'"{word}"*' for word in query.split()])
                        self.assertEqual(rows(library, "SELECT o.asset_id FROM ocr_text JOIN ocr o ON o.id = ocr_text.rowid "
                                                       "WHERE ocr_text MATCH ?", match), [(page,)])
                for name in PAGES:  # opened in the app since
                    library.cache_image(f"icloud|{name}", "display", Path(folder, f"{name}.medium.jpg").read_bytes()) \
                        if rendition == "thumb" else None

    def check_people(self, *flags: str) -> None:
        portraits = json.loads((ROOT / "fixtures/portraits/manifest.json").read_text())["assets"]
        with tempfile.TemporaryDirectory() as folder:
            library = Library(Path(folder))
            models = Path(MODELS).resolve()
            models.mkdir(parents=True, exist_ok=True)
            (library.data / "models").symlink_to(models)
            photos: dict[str, set[str]] = {}
            for portrait in portraits:
                image = (ROOT / "fixtures/portraits" / portrait["file"]).read_bytes()
                if portrait["file"].startswith("crop-"):
                    library.add_person(portrait["file"], portrait["person"], image)
                else:
                    library.add(portrait["file"], image)
                    photos.setdefault(portrait["person"], set()).add(portrait["file"])
            for asset in cc0_assets()[:20]:
                library.add(asset["id"], (ROOT / "fixtures/cc0" / asset["file"]).read_bytes())
            done = self.worker(library, "build", "--json-progress", *flags)[-1]["faces"]
            self.assertEqual((done["provider"], done["failed"], done["waiting"]), ("cpu" if flags else "cuda", 0, 0))
            self.assertGreaterEqual(done["found"], sum(map(len, photos.values())))
            found = people(library)
            for portrait in portraits:
                if portrait["file"].startswith("crop-"):
                    person, own = portrait["person"], found[f"{portrait['file']}-0"]
                    with self.subTest(person=person):
                        print(f"{done['provider']}  {person}: {[(photo, round(score, 2)) for photo, score in own.items()]}")
                        self.assertEqual(own.keys(), photos[person])
            # The names the build stored (#679) find the same: these photos have no date, so no face links to another.
            named: dict[str, set[str]] = {}
            for person, photo in rows(library, "SELECT n.person, p.asset_id FROM face_names n JOIN face_photos p ON p.id = n.photo"):
                named.setdefault(person, set()).add(photo)
            self.assertEqual(named, {portrait["file"]: photos[portrait["person"]] for portrait in portraits
                                     if portrait["file"].startswith("crop-")})

    def test_the_cover_directions_are_what_the_tool_makes(self):
        cosines = subprocess.run(["uv", "run", "--isolated", "--no-project", "--with", "numpy==2.5.5", "--with", "onnxruntime==1.32.0",
                                  "--with", "sentencepiece==0.2.3", "python", "-c", COVER_DIRECTIONS, WORKER.parent,
                                  ROOT / "tools/index", Path(MODELS).resolve()], stdout=subprocess.PIPE, text=True, check=True).stdout.split()
        self.assertEqual(len(cosines), 5)
        self.assertGreater(min(map(float, cosines)), 0.999)

    def test_the_helper_gives_the_vectors_of_the_model_as_it_is(self):
        """What keeps its memory low (SiglipTexts) changes no bit of them, and does keep it low (#561)."""
        texts = [*TEXT, "", "\u00e9t\u00e9 \u00e0 la plage", "\u6d77\u8fba\u306e\u72ac", "a long walk " * 40]
        models = Path(MODELS).resolve()
        plain = subprocess.run(["uv", "run", "--isolated", "--no-project", "--with", "numpy==2.5.5", "--with", "onnxruntime==1.32.0",
                                "--with", "sentencepiece==0.2.3", "python", "-c", PLAIN_TEXTS, WORKER.parent, models],
                               input=json.dumps(texts), stdout=subprocess.PIPE, text=True, check=True).stdout.split()
        with tempfile.TemporaryDirectory() as folder:
            Path(folder, "models").symlink_to(models)
            uv = {variable: subprocess.run(["uv", *where, "dir"], stdout=subprocess.PIPE, text=True, check=True).stdout.strip()
                  for variable, where in {"UV_CACHE_DIR": ["cache"], "UV_PYTHON_INSTALL_DIR": ["python"]}.items()}
            with subprocess.Popen(["uv", "run", "--script", WORKER, "embed", "--serve", "--json", "--data-dir", folder],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                                  env=os.environ | uv | {"HOME": folder, "XDG_CACHE_HOME": f"{folder}/cache"}) as helper:
                for text, expected in zip(texts, plain, strict=True):
                    helper.stdin.write(json.dumps({"text": text}) + "\n")
                    helper.stdin.flush()
                    with self.subTest(text=text):
                        self.assertEqual(json.loads(helper.stdout.readline())["vector"], expected)
                [worker] = [pid for task in Path(f"/proc/{helper.pid}/task").iterdir() for pid in (task / "children").read_text().split()]
                held = int(re.search(r"VmRSS:\s+(\d+)", Path(f"/proc/{worker}/status").read_text())[1]) // 1024
                print(f"the helper holds {held} MB")
                self.assertLess(held, 450)
                helper.stdin.close()
            # Where onnxruntime keeps what it would report to Microsoft, which it does by default.
            self.assertEqual([path.name for path in Path(folder).rglob("*") if "onnxruntime" in str(path)], [])

    def test_a_large_face_is_not_found_again_in_pieces(self):
        portraits = [p for p in sorted((ROOT / "fixtures/portraits").glob("*.jpg")) if not p.name.startswith("crop-")]
        run = subprocess.run(["uv", "run", "--isolated", "--no-project", "--with", "onnxruntime==1.32.0",
                              "--with", "opencv-python-headless==5.1.0.95", "--with", "pillow==13.0.0", "python", "-c",
                              COUNT_FACES, WORKER.parent, Path(MODELS).resolve(), *portraits],
                             stdout=subprocess.PIPE, text=True, check=True)
        for name, (as_is, enlarged) in json.loads(run.stdout).items():
            with self.subTest(portrait=name):
                self.assertEqual(enlarged, as_is)

    def test_people_on_the_cpu(self):
        self.check_people("--cpu")

    @unittest.skipIf(chitra_index.gpu_problem(), "no usable NVIDIA GPU")
    def test_people_on_the_gpu(self):
        self.check_people()

    def test_a_full_size_original_is_decoded_small(self):
        run = subprocess.run(["uv", "run", "--isolated", "--no-project", "--with", "pillow==13.0.0", "--with", "numpy==2.5.5",
                              "python", "-c", LOAD_ORIGINAL, WORKER.parent], capture_output=True, text=True, check=True)
        shape, grown_kb = json.loads(run.stdout)
        self.assertEqual(shape, [2048, 1536, 3])  # turned upright
        self.assertLess(grown_kb, 120_000)  # the whole picture takes 190 MB

    def test_text_on_the_cpu(self):
        self.check_text("--cpu")

    @unittest.skipIf(chitra_index.gpu_problem(), "no usable NVIDIA GPU")
    def test_text_on_the_gpu(self):
        self.check_text()

    @unittest.skipIf(chitra_index.gpu_problem(), "no usable NVIDIA GPU")
    def test_pages_full_of_text_stay_on_the_gpu(self):
        """Each has lines of other widths, whose memory used to add up to the limit (#551)."""
        with tempfile.TemporaryDirectory() as folder:
            library = Library(Path(folder))
            models = Path(MODELS).resolve()
            models.mkdir(parents=True, exist_ok=True)
            (library.data / "models").symlink_to(models)
            words = " ".join(PAGES.values()).split()
            pages = {f"page{n}": "\n".join(" ".join(words[(n * line + i) % len(words)] for i in range(10 + (n + line) % 12))
                                           for line in range(65)) for n in range(1, 9)}
            subprocess.run(["uv", "run", "--isolated", "--no-project", "--with", "pillow==13.0.0", "python", "-c", RENDER],
                           input=json.dumps({f"{folder}/{name}": (text, 16) for name, text in pages.items()}), text=True, check=True)
            for name in pages:
                library.add(name, Path(folder, f"{name}.thumb.jpg").read_bytes(), media_kinds=chitra_index.SCREENSHOT)
                library.cache_image(f"icloud|{name}", "display", Path(folder, f"{name}.medium.jpg").read_bytes())
            events = self.worker(library, "build", "--json-progress")
            self.assertEqual([e["message"] for e in events if e["event"] == "warning"], [])
            self.assertEqual((events[-1]["text"]["provider"], events[-1]["text"]["read"]), ("cuda", len(pages)))

    def test_retrieval_on_the_cpu(self):
        self.assertEqual(self.check_retrieval("--cpu")["provider"], "cpu")

    @unittest.skipIf(chitra_index.gpu_problem(), "no usable NVIDIA GPU")
    def test_retrieval_on_the_gpu(self):
        self.assertEqual(self.check_retrieval()["provider"], "cuda")


ON_THE_GPU_OR_NOT = """
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import chitra_index, chitra_reader
reader, models = chitra_index.Reader(), Path(sys.argv[2])
try:
    session = chitra_reader.Session(reader.marker(models).parent, reader.path(models, reader.tokenizer), int(sys.argv[3]))
    session.read("a red disc", [session.drawn()])
except Exception as error:
    print("failed")
else:
    print("ran")
"""


@unittest.skipUnless(MODELS and READER_WEIGHTS, "set CHITRA_INDEX_MODELS, and CHITRA_READER_WEIGHTS to the reader's weights")
@unittest.skipIf(chitra_index.gpu_problem(), "no usable NVIDIA GPU")
class ReaderModelTest(unittest.TestCase):
    def workers(self, folder: str) -> list[str]:
        """The processes that have this library's folder among their arguments, but for this one."""
        found = []
        for process in Path("/proc").iterdir():
            with contextlib.suppress(OSError):
                if process.name.isdecimal() and int(process.name) != os.getpid() and folder.encode() in (process / "cmdline").read_bytes():
                    found.append(process.name)
        return found

    def test_the_gpu_says_how_much_memory_is_free(self):
        free, total = chitra_index.gpu_memory()
        self.assertGreater(total, 1 << 30)
        self.assertLess(free, total)  # the driver itself takes some

    def test_it_is_made_from_the_weights_and_tells_photos_apart(self):
        reader = chitra_index.Reader()
        for file in reader.files:  # or the worker would download it
            self.assertEqual(chitra_index.size_of(Path(READER_WEIGHTS, file.name)), file.size, f"{file.name} in CHITRA_READER_WEIGHTS")
        Path(MODELS).mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=Path(MODELS).resolve()) as folder:  # /tmp may be memory
            library = Library(Path(folder))
            models = library.data / "models"
            for asset in cc0_assets():
                library.add(asset["id"], (ROOT / "fixtures/cc0" / asset["file"]).read_bytes())
            for file in reader.files:
                path = reader.path(models, file)
                path.parent.mkdir(parents=True, exist_ok=True)
                path.symlink_to(Path(READER_WEIGHTS, file.name).resolve())

            def worker(*argv: str) -> list[dict]:
                run = subprocess.run(["uv", "run", "--script", WORKER, *argv, *library.args], stdout=subprocess.PIPE, text=True)
                self.assertEqual(run.returncode, 0, run.stdout)
                return [json.loads(line) for line in run.stdout.splitlines()]

            events = worker("reader", "get", "--json-progress")  # which compares the checksums of what it made
            print("self-check", events[-1]["self_check"])
            self.assertNotIn("download", {event["event"] for event in events})
            [last] = [event for event in events if event["event"] == "progress"][-1:]
            self.assertEqual((last["done"], last["total"]), (reader.layers, reader.layers))
            self.assertTrue(Path(READER_WEIGHTS, "model.safetensors").is_file())
            self.assertEqual(worker("reader", "status", "--json"),
                             [{"usable": True, "reason": None, "ready": True, "missing_bytes": 0, "runtime_downloaded": True}])

            command = ["uv", "run", "--offline", "--script", WORKER, "check", "--serve", "--json", *library.args]
            for stop in (lambda helper: helper.stdin.close(), lambda helper: helper.terminate()):
                with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as helper:
                    for text, (fit, others) in READER.items():
                        photos = sorted(fit | others)
                        helper.stdin.write(json.dumps({"text": text, "photos": photos}) + "\n")
                        helper.stdin.flush()
                        found = dict(zip(photos, json.loads(helper.stdout.readline())["p"], strict=True))
                        print(f"{text!r}: {found}")
                        with self.subTest(text=text):
                            self.assertGreater(min(found[photo] for photo in fit), 0.5)
                            self.assertLess(max(found[photo] for photo in others), 0.5)
                    self.assertTrue(self.workers(folder))
                    stop(helper)
                    helper.stdout.read()  # which ends when the last of them has
                    helper.wait(60)
                self.assertEqual(self.workers(folder), [])

            # All of the pack at once, in many sizes and up to the largest, within its memory.
            every = [asset["id"] for asset in cc0_assets()]
            # The second is of letters so rare that each takes several tokens.
            for question in ("a city " + "and its lights " * 100, "\U00013000\U00013080" * 1500):
                [answer] = worker("check", "--json", "--text", question, *every)
                self.assertEqual(len(answer["p"]), len(every))
                self.assertNotIn(None, answer["p"])

            # Without the memory or the GPU it fails, and prints nothing of its own where the answers go. By default onnxruntime
            # says so there, and goes on with the processor.
            packages = [arg for dep in chitra_index.READER_DEPENDENCIES for arg in ("--with", dep)]
            for name, memory, env in (("too little memory", 1 << 30, {}), ("no GPU", reader.session_memory, {"CUDA_VISIBLE_DEVICES": "-1"})):
                with self.subTest(name):
                    run = subprocess.run(["uv", "run", "--isolated", "--no-project", *packages, "python", "-c", ON_THE_GPU_OR_NOT,
                                          WORKER.parent, models, str(memory)], stdout=subprocess.PIPE, text=True, check=True,
                                         env=os.environ | env)
                    self.assertEqual(run.stdout.split(), ["failed"])


if __name__ == "__main__":
    unittest.main()
