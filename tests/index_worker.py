"""Shared by the image index tests: the worker as a module, and catalogs to point it at.

Run as a script it is the worker with a stand-in model, for tests that need a real process.
KILL_AFTER=<signal>:<batches> makes it signal itself once that many batches are embedded, and
KILL_AFTER_TEXTS once that many photos' text is read."""
import importlib.util
import json
import os
from pathlib import Path
import sqlite3
import struct
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
WORKER = ROOT / "share/index/chitra_index.py"
sys.path.insert(0, str(ROOT / "sync/src"))
from chitra_sync import schema  # noqa: E402

spec = importlib.util.spec_from_file_location("chitra_index", WORKER)
chitra_index = importlib.util.module_from_spec(spec)
sys.modules["chitra_index"] = chitra_index
spec.loader.exec_module(chitra_index)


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

    def download(self, models: Path, report) -> None:
        if self.fail_download:
            raise chitra_index.IndexFailure("download_failed", "no network")
        models.mkdir(exist_ok=True)
        (models / "fake").touch()

    def embed_texts(self, models: Path, texts) -> list[bytes]:
        return [vector(text) for text in texts]

    def image_embedder(self, models: Path, use_gpu: bool):
        return FakeImages(self, "cuda" if use_gpu else "fake")


class FakeOcr:
    """Reads the lines below an image's vector."""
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
        text = text.partition("\n")[2]
        if text == "damaged":
            raise ValueError(text)
        return text

    def size(self, image: str) -> tuple[int, int]:
        return len(image), 1

    def read(self, image: str) -> list[str]:
        stop_after("KILL_AFTER_TEXTS", len(self.ocr.read))
        self.ocr.read.append(image)
        return image.splitlines()


def stop_after(variable: str, done: int) -> None:
    signum, _, after = os.environ.get(variable, "").partition(":")
    if signum and done == int(after):
        os.kill(os.getpid(), int(signum))
        time.sleep(30)


class FakeImages:
    warning, batch = "", 2

    def __init__(self, model: FakeModel, provider: str):
        self.model, self.provider, self.batches = model, provider, 0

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

    def indexed(self) -> set[str]:
        db = sqlite3.connect(self.data / "index.db")
        try:
            return {row[0] for row in db.execute("SELECT asset_id FROM embeddings")}
        finally:
            db.close()


def cc0_assets() -> list[dict]:
    return json.loads((ROOT / "fixtures/cc0/manifest.json").read_text())["assets"]


if __name__ == "__main__":
    sys.exit(chitra_index.main(sys.argv[1:], FakeModel(), FakeOcr()))
