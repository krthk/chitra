"""Shared by the image index tests: the worker as a module, and catalogs to point it at.

Run as a script it is the worker with a stand-in model, for tests that need a real process.
KILL_AFTER=<signal>:<batches> makes it signal itself once that many batches are embedded, and
KILL_AFTER_TEXTS once that many photos' text is read, KILL_AFTER_FACES once that many were looked at for faces.
ASKED is a file that gets a line with the arguments of each one. OTHERS_SECONDS replaces the worker's.
GPU_FAILS=1: there is a GPU, and it fails at reading text.
SERVE_IDLE is how many seconds `embed --serve` and `check --serve` wait, and SERVE_PIDS a file that gets a line for each one
started. READER_GPU=<free>:<all>, in bytes, is a GPU for the reader, without which there is none, KILL_READER=<signal> makes
it signal itself while it makes its file, and READER_HUB is where that downloads from."""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import signal
import sqlite3
import struct
import sys
import tempfile
import time
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
WORKER = ROOT / "share/index/chitra_index.py"
sys.path.insert(0, str(ROOT / "sync/src"))
from chitra_sync import schema  # noqa: E402
from chitra_sync.db import face_crop_rel_path  # noqa: E402

spec = importlib.util.spec_from_file_location("chitra_index", WORKER)
chitra_index = importlib.util.module_from_spec(spec)
sys.modules["chitra_index"] = chitra_index
spec.loader.exec_module(chitra_index)

# Naming the faces (#679) is for the suites that test it to choose, whatever is installed: in the others a build names
# nothing, as one from before names did, and the app reads the faces without names. tests/test_index_names.py chooses
# it, in this process with `naming()` and in a worker process with INDEX_NAMES=1. It needs numpy, which the worker's
# own environment has (its script header); CMakeLists.txt runs that suite with a Python that has it.
HAS_NUMPY = importlib.util.find_spec("numpy") is not None
name_all_faces = chitra_index.name_all_faces
gpu_problem = chitra_index.gpu_problem
if os.environ.get("INDEX_NAMES") != "1":
    chitra_index.name_all_faces = lambda db, faces, args, report=None: None


def naming() -> mock._patch:
    """The worker names the faces, in this process."""
    return mock.patch.object(chitra_index, "name_all_faces", name_all_faces)


def nvidia(capability: tuple[int, int] | None, version: int = 13000) -> mock._patch:
    """A computer whose NVIDIA driver says this of its GPU; None: that call fails."""
    def give(value):
        return lambda out, *_: setattr(out._obj, "value", value) or 0

    def attribute(out, which, device):
        return give(capability[{75: 0, 76: 1}[which]])(out) if capability else 1
    driver = mock.Mock(cuInit=lambda flags: 0, cuDeviceGetCount=give(1), cuDriverGetVersion=give(version),
                       cuDeviceGet=give(0), cuDeviceGetAttribute=attribute)
    return mock.patch.object(chitra_index.ctypes, "CDLL", return_value=driver)


def vector(text: str) -> bytes:
    """Of the first line: an image may hold text below it."""
    text = text.partition("\n")[0]
    values = [float(v) for v in text.split()]
    length = sum(v * v for v in values) ** 0.5
    return struct.pack("<4e", *(v / length for v in values))


class FakeModel:
    """A cached "image" is a text file holding its own vector, and so is a query. Photos that
    point along the last axis look like they hold text."""
    text_prompts, text_threshold = ("0 0 0 1",), 0.9
    name, revision, dim, gpu_runtime = "fake", "1", 4, False
    fail_download = False

    def __init__(self):
        self.embedded: list[bytes] = []

    def downloaded(self, models: Path) -> bool:
        return (models / "fake").exists()

    def missing_bytes(self, models: Path) -> int:
        return 0 if self.downloaded(models) else 700

    def download(self, models: Path, report) -> None:
        if self.fail_download:
            raise chitra_index.IndexFailure("download_failed", "no network")
        models.mkdir(exist_ok=True)
        (models / "fake").touch()

    def text_embedder(self, models: Path):
        return FakeTexts()

    def image_embedder(self, models: Path, use_gpu: bool):
        return FakeImages(self, "cuda" if use_gpu else "fake")


class FakeTexts:
    def embed(self, texts) -> list[bytes]:
        return [vector(text) for text in texts]


class FakeOcr:
    """Reads the lines below an image's vector, other than its faces."""
    name = "fake-ocr"

    def __init__(self):
        self.read: list[str] = []

    def reader(self, use_gpu: bool):
        return FakeReader(self, "cuda" if use_gpu else "fake")


class FakeReader:
    warning = ""

    def __init__(self, ocr: FakeOcr, provider: str):
        self.ocr, self.provider = ocr, provider

    def load(self, path: str) -> str:
        text = Path(path).read_text()
        vector(text)
        text = "\n".join(line for line in text.split("\n")[1:] if not line.startswith("face "))
        if text == "damaged":
            raise ValueError(text)
        return text

    def size(self, image: str) -> tuple[int, int]:
        return len(image), 1

    def read(self, image: str) -> list[str]:
        if self.provider == "cuda" and os.environ.get("GPU_FAILS"):
            raise RuntimeError("out of memory")
        stop_after("KILL_AFTER_TEXTS", len(self.ocr.read))
        self.ocr.read.append(image)
        return image.splitlines()


class FakeFaces:
    """Finds a face in each "face <vector>" line of an image, 10 pixels wide at "@ <x> <y>" if the line says, in an
    image of the size a line "size <width> <height>" gives."""
    name = "fake-faces"
    fail_download = False

    def __init__(self):
        self.looked_at: list[str] = []

    def downloaded(self, models: Path) -> bool:
        return (models / "fake-faces").exists()

    def missing_bytes(self, models: Path) -> int:
        return 0 if self.downloaded(models) else 30

    def download(self, models: Path, report) -> None:
        if self.fail_download:
            raise chitra_index.IndexFailure("download_failed", "no network")
        models.mkdir(exist_ok=True)
        (models / "fake-faces").touch()

    def reader(self, models: Path, use_gpu: bool):
        return FakeFaceReader(self, "cuda" if use_gpu else "fake")


class FakeFaceReader:
    warning = ""

    def __init__(self, faces: FakeFaces, provider: str):
        self.faces, self.provider = faces, provider

    def load(self, path: str) -> str:
        text = Path(path).read_text()
        vector(text)
        if "damaged" in text:
            raise ValueError(text)
        return text

    def size(self, image: str) -> tuple[int, int]:
        sizes = [line.split()[1:] for line in image.splitlines() if line.startswith("size ")]
        return tuple(map(int, sizes[0])) if sizes else (len(image), 1)

    def read(self, image: str) -> list:
        stop_after("KILL_AFTER_FACES", len(self.faces.looked_at))
        self.faces.looked_at.append(image)
        found = []
        for n, line in enumerate(image.splitlines()):
            if line.startswith("face "):
                face, _, at = line[5:].partition("@")
                x, y = map(int, at.split()) if at else (n, 0)
                found.append(chitra_index.Face(x, y, *((10, 10) if at else (50, 60)), 0.9, vector(face)))
        return found


def model_file(name: str, content: bytes):
    return chitra_index.ModelFile(name, len(content), hashlib.sha256(content).hexdigest())


class FakeChecker(chitra_index.Reader):
    """The reader, with a question and a photo that fit as much as their vectors are alike. Its file is the weights turned
    round, and it counts its sessions."""
    repo, revision, gpu_runtime, layers = "fake/reader", "1", False, 2
    contents = {"model.safetensors": b"0123456789" * 300, "tokenizer.json": b"words"}
    weights, tokenizer = (model_file(*item) for item in contents.items())
    files = (tokenizer, weights)
    made_files = (model_file("reader.onnx.data", contents["model.safetensors"][::-1]), model_file("reader.onnx", b"graph of words"))
    known = (("1 0 0 0", 1.0), ("0 1 0 0", 0.0))

    def __init__(self, hub: str = ""):
        self.hub, self.sessions, self.fails, self.off_by = hub, 0, "", 0.0

    def convert(self, weights: Path, tokenizer: Path, folder: Path, step) -> None:
        (folder / "reader.onnx.data").write_bytes(weights.read_bytes()[::-1])
        step(1)
        if signum := os.environ.get("KILL_READER"):
            os.kill(os.getpid(), int(signum))
            time.sleep(30)
        (folder / "reader.onnx").write_bytes(b"graph of " + tokenizer.read_bytes())
        step(2)

    def session(self, models: Path):
        self.sessions += 1
        if self.fails == "start":
            raise RuntimeError("no CUDA")
        return FakeSession(self)


class FakeSession:
    def __init__(self, reader: FakeChecker):
        self.reader = reader

    def load(self, path: str) -> bytes:
        return vector(Path(path).read_text())

    def drawn(self) -> bytes:
        return vector("1 0 0 0")

    def read(self, question: str, pictures: list[bytes]) -> list[float]:
        if self.reader.fails == "run":
            raise RuntimeError("out of memory")
        return [sum(a * b for a, b in zip(*(struct.unpack("<4e", v) for v in (vector(question), picture)))) + self.reader.off_by
                for picture in pictures]


def stop_after(variable: str, done: int) -> None:
    signum, _, after = os.environ.get(variable, "").partition(":")
    if signum and done == int(after):
        os.kill(os.getpid(), int(signum))
        time.sleep(30)


class FakeImages:
    warning, on_gpu = "", 2  # photos a batch on the GPU

    def __init__(self, model: FakeModel, provider: str):
        self.model, self.provider, self.batches = model, provider, 0
        self.batch = self.on_gpu if provider == "cuda" else 2

    def load(self, path: str) -> bytes:
        return vector(Path(path).read_text())

    def embed(self, images: list) -> list[bytes]:
        stop_after("KILL_AFTER", self.batches)
        self.batches += 1
        self.model.embedded += images
        return images


class Library:
    """A synthetic catalog and cache in a temporary folder."""

    def __init__(self, root: Path):
        self.data, self.cache = root / "data", root / "cache"
        self.data.mkdir()
        self.cache.mkdir()
        self.catalog = self.data / "catalog.db"
        schema.migrate(self.catalog, migrations=schema.load_migrations(ROOT / "share/migrations"))
        self.args = ["--data-dir", str(self.data), "--cache-dir", str(self.cache)]

    def sql(self, statement: str, *values) -> None:
        db = sqlite3.connect(self.catalog)
        with db:
            db.execute(statement, values)
        db.close()

    def add(self, asset: str, image: bytes | None, *, source="icloud", checksum=None, tier="thumb", key=None,
            **columns) -> None:
        checksum = f"ck-{asset}" if checksum is None else checksum
        self.sql("INSERT INTO masters (source_id, master_id, thumb_checksum) VALUES (?, ?, ?)",
                 source, f"m-{asset}", checksum)
        columns = {"source_id": source, "asset_id": asset, "master_id": f"m-{asset}", **columns}
        self.sql(f"INSERT INTO assets ({', '.join(columns)}) VALUES ({', '.join('?' * len(columns))})",
                 *columns.values())
        if image is not None:
            self.cache_image(key or checksum or f"{source}|{asset}", tier, image)

    def cache_image(self, key: str, tier: str, image: bytes, suffix=".jpg") -> None:
        rel = f"{tier}s/{chitra_index.key_hash(key)}{suffix}"
        path = self.cache / rel
        path.parent.mkdir(exist_ok=True)
        path.write_bytes(image)
        self.sql("INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES (?, ?, ?)", key, tier, rel)

    def add_person(self, person: str, name: str, *crops: bytes | None, merged_into="") -> None:
        """crops: the reference pictures, None for one that isn't downloaded yet."""
        self.sql("INSERT INTO people (source_id, person_id, full_name, merge_target) VALUES ('icloud', ?, ?, ?)",
                 person, name, merged_into)
        for n, image in enumerate(crops):
            self.sql("INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES ('icloud', ?, ?, ?)",
                     f"{person}-{n}", person, image is not None)
            if image is not None:
                self.write_crop(f"{person}-{n}", image)

    def write_crop(self, crop: str, image: bytes) -> None:
        path = self.cache / face_crop_rel_path(crop)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(image)

    def indexed(self) -> set[str]:
        db = sqlite3.connect(self.data / "index.db")
        try:
            return {row[0] for row in db.execute("SELECT asset_id FROM embeddings")}
        finally:
            db.close()


class WorkerTest(unittest.TestCase):
    """The worker in this process, with the stand-ins, on a library of its own."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        for signum in (signal.SIGINT, signal.SIGTERM):  # main() installs its own
            self.addCleanup(signal.signal, signum, signal.getsignal(signum))
        self.addCleanup(os.umask, os.umask(0o077))
        self.nice = self.patch(os, "nice")
        self.patch(chitra_index, "gpu_problem", return_value="none in this test")
        self.library = Library(Path(folder.name))
        self.model, self.ocr, self.faces, self.reader = FakeModel(), FakeOcr(), FakeFaces(), FakeChecker()

    def patch(self, target, name: str, **options) -> mock.Mock:
        patcher = mock.patch.object(target, name, **options)
        self.addCleanup(patcher.stop)
        return patcher.start()

    def run_worker(self, *argv: str) -> tuple[int, list]:
        """The exit code and every JSON line."""
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = chitra_index.main([*argv, *self.library.args], self.model, self.ocr, self.faces, self.reader)
        return code, [json.loads(line) for line in out.getvalue().splitlines()]

    def build(self, *argv: str) -> dict:
        code, lines = self.run_worker("build", "--json-progress", *argv)
        self.assertEqual(code, 0, lines)
        self.assertEqual(lines[-1]["event"], "done")
        return lines[-1]

    def status(self) -> dict:
        code, lines = self.run_worker("status", "--json")
        self.assertEqual(code, 0, lines)
        return lines[0]

    def face_status(self) -> dict:
        """What `status` says of faces, but whether they are to be named again (tests/test_index_names.py)."""
        faces = self.status()["faces"]
        del faces["names_due"]
        return faces

    def larger(self, size: str) -> list[str]:
        code, lines = self.run_worker("larger", size, "--json")
        self.assertEqual(code, 0, lines)
        self.assertLessEqual({photo["source"] for photo in lines[0]}, {"icloud"})
        return [photo["id"] for photo in lines[0]]

    # What the app will find (it reads the index itself: src/indexreader.cpp).

    def index(self, sql: str, *values) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db, db:
            return db.execute(sql, values).fetchall()

    def with_word(self, word: str) -> list[str]:
        """The photos with a word that begins like this."""
        return [asset for asset, in self.index("SELECT o.asset_id FROM ocr_text JOIN ocr o ON o.id = ocr_text.rowid "
                                               "WHERE ocr_text MATCH ? ORDER BY o.asset_id", f'"{word}"*')]

    def with_face(self, face: bytes) -> list[str]:
        """The photos in which exactly this face was found, given as in an image: "face <vector>"."""
        return [asset for asset, in self.index("SELECT DISTINCT p.asset_id FROM faces f JOIN face_photos p ON p.id = f.photo "
                                               "WHERE f.vector = ? AND p.model = ? ORDER BY p.asset_id",
                                               vector(face.decode().removeprefix("face ")), self.faces.name)]

    def looks_like(self, asset: str) -> bytes:
        [[found]] = self.index("SELECT vector FROM embeddings WHERE asset_id = ?", asset)
        return found

    def crops(self) -> dict[str, bytes | None]:
        """The reference pictures that were looked at, and the face in each."""
        return dict(self.index("SELECT crop_id, vector FROM face_crops WHERE model = ? ORDER BY crop_id", self.faces.name))

    def assertFails(self, code: str, *argv: str):
        exit_code, lines = self.run_worker(*argv)
        self.assertEqual((exit_code, lines[-1]["error"]["code"]), (chitra_index.EXIT[code], code))


def cc0_assets() -> list[dict]:
    return json.loads((ROOT / "fixtures/cc0/manifest.json").read_text())["assets"]


if __name__ == "__main__":
    chitra_index.SERVE_IDLE_SECONDS = float(os.environ.get("SERVE_IDLE", chitra_index.SERVE_IDLE_SECONDS))
    chitra_index.OTHERS_SECONDS = float(os.environ.get("OTHERS_SECONDS", chitra_index.OTHERS_SECONDS))
    if os.environ.get("GPU_FAILS"):
        chitra_index.gpu_problem = lambda: None
    if "--serve" in sys.argv:
        with open(os.environ.get("SERVE_PIDS", os.devnull), "a") as pids:
            pids.write(f"{os.getpid()}\n")
    with open(os.environ.get("ASKED", os.devnull), "a") as asked:
        asked.write(" ".join(sys.argv[1:]) + "\n")
    if gpu := os.environ.get("READER_GPU"):
        chitra_index.gpu_problem, chitra_index.gpu_memory = lambda: None, lambda: tuple(map(int, gpu.split(":")))
    sys.exit(chitra_index.main(sys.argv[1:], FakeModel(), FakeOcr(), FakeFaces(), FakeChecker(os.environ.get("READER_HUB", ""))))
