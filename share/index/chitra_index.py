#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.12"
# dependencies = [
#   "numpy==2.5.5",
#   "onnxruntime==1.32.0",
#   "pillow==13.0.0",
#   "sentencepiece==0.2.3",
# ]
# [tool.uv]
# exclude-newer = "2026-12-23T00:00:00Z"
# ///
"""Chitra's local image index (#435): find photos by description or by likeness.

    uv run --script chitra_index.py build  [--json-progress] [--limit N] [--batch B] [--cpu]
    uv run --script chitra_index.py status [--json]
    uv run --script chitra_index.py query  (--text TEXT | --like [SOURCE:]ID) [--top N] [--json]

Nothing runs this unless the user asks. `build` embeds the thumbnails Chitra has already
cached into <data>/index.db, a disposable file beside the catalog, which is only ever read.
The command line, JSON and exit codes are a contract: docs/architecture.md, "Image index".

Imports outside the standard library stay inside the functions that need them, so `status`
is quick and the tests run without the model or its runtime.
"""
from __future__ import annotations

import argparse
from collections.abc import Callable, Iterator
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import ctypes
from dataclasses import dataclass
import fcntl
import hashlib
import heapq
import json
import os
from pathlib import Path
import shutil
import signal
import sqlite3
import struct
import subprocess
import sys
import time
import urllib.request

FORMAT_VERSION = 1
SOURCE = "icloud"

# The script's own dependencies are the CPU runtime (160 MB installed). With a usable NVIDIA
# GPU, `build` restarts itself on this set instead (2.4 GB, mostly CUDA libraries), so nobody
# else downloads it. Keep the shared pins equal to the ones above (tests/test_index.py checks).
GPU_DEPENDENCIES = ["numpy==2.5.5", "onnxruntime-gpu[cuda,cudnn]==1.32.0", "pillow==13.0.0", "sentencepiece==0.2.3"]
EXCLUDE_NEWER = "2026-12-23T00:00:00Z"
MIN_CUDA_VERSION = 13000  # what onnxruntime-gpu 1.32 is built for: driver 580 or newer
GPU_ENV_MARKER = "CHITRA_INDEX_GPU_RUNTIME"
GPU_MEMORY_LIMIT = 2 << 30

# Exit codes start at 10 because uv itself exits with 1 or 2 when it can't start the script.
EXIT = {
    "model_missing": 10,
    "index_missing": 11,
    "index_mismatch": 12,
    "download_failed": 13,
    "locked": 14,
    "catalog_unavailable": 15,
    "not_indexed": 16,
    "usage": 64,
    "internal": 70,
    "cancelled": 130,
}


class IndexFailure(Exception):
    def __init__(self, code: str, message: str):
        super().__init__(message)
        self.code = code


class Cancelled(BaseException):
    """SIGINT or SIGTERM. Raised wherever the main thread is: every write is a transaction."""


# --- the model -------------------------------------------------------------------------------

@dataclass(frozen=True)
class ModelFile:
    name: str
    size: int
    sha256: str


class Siglip2:
    """SigLIP 2 base, 224 px (Apache 2.0): Google's weights as exported by onnx-community.

    The fp16 weights match the full-precision model; the int8 vision tower does not (it
    loses expected photos from the top results), so don't swap it in to save space."""

    name = "siglip2-base-patch16-224"
    repo = "onnx-community/siglip2-base-patch16-224-ONNX"
    revision = "dedd1e35000301332db9d8d769b3c0f9d5af72ad"
    dim = 768
    vision = ModelFile("onnx/vision_model_fp16.onnx", 186039516,
                       "a1959f7bd3993a607e48839f6d01e25b876fe76afda301b028b78eef68aabd95")
    text = ModelFile("onnx/text_model_fp16.onnx", 564862230,
                     "711da56ada0a4aa11c7dd3320df741081a3cae4f0ae1b5e5c6d5b294738d0eb0")
    tokenizer = ModelFile("tokenizer.model", 4241003,
                          "61a7b147390c64585d6c3543dd6fc636906c9af3865a5548f27f31aee1d4c8e2")
    files = (vision, text, tokenizer)
    text_tokens = 64
    gpu_runtime = True  # wants GPU_DEPENDENCIES when there is a GPU; the tests' stand-in doesn't

    def path(self, models: Path, file: ModelFile) -> Path:
        return models / self.name / self.revision[:12] / Path(file.name).name

    def downloaded(self, models: Path) -> bool:
        """Files get their final name only after their checksum matched, so size is enough here."""
        return all(p.is_file() and p.stat().st_size == f.size
                   for f in self.files for p in [self.path(models, f)])

    def download(self, models: Path, report: Callable[[dict], None]) -> None:
        total = sum(f.size for f in self.files)
        before = 0
        for file in self.files:
            target = self.path(models, file)
            if not (target.is_file() and target.stat().st_size == file.size):
                target.parent.mkdir(parents=True, exist_ok=True)
                self._fetch(file, target, lambda n: report(
                    {"event": "download", "done_bytes": before + n, "total_bytes": total}))
            before += file.size
        report({"event": "download", "done_bytes": total, "total_bytes": total})

    def _fetch(self, file: ModelFile, target: Path, progress: Callable[[int], None]) -> None:
        url = f"https://huggingface.co/{self.repo}/resolve/{self.revision}/{file.name}"
        part = target.with_name(target.name + ".part")
        digest, done = hashlib.sha256(), 0
        try:
            with urllib.request.urlopen(url, timeout=60) as response, part.open("wb") as out:
                while chunk := response.read(1 << 20):
                    out.write(chunk)
                    digest.update(chunk)
                    done += len(chunk)
                    progress(done)
            if digest.hexdigest() != file.sha256:
                raise OSError("its checksum doesn't match")
            os.replace(part, target)
        except (OSError, ValueError) as error:  # URLError and timeouts are OSErrors
            raise IndexFailure("download_failed", f"Couldn't download {file.name}: {error}") from error
        finally:
            part.unlink(missing_ok=True)

    def image_embedder(self, models: Path, use_gpu: bool) -> SiglipImages:
        return SiglipImages(self.path(models, self.vision), use_gpu)

    def embed_text(self, models: Path, text: str) -> bytes:
        """Always on the CPU: one short text takes 40 ms there, and starting CUDA takes longer."""
        import numpy as np
        import onnxruntime as ort
        import sentencepiece

        tokenizer = sentencepiece.SentencePieceProcessor(model_file=str(self.path(models, self.tokenizer)))
        # The model was trained on lowercase text, ending in <eos> (1) and padded with <pad> (0).
        tokens = [*tokenizer.encode(text.lower())[:self.text_tokens - 1], 1]
        ids = np.zeros((1, self.text_tokens), dtype=np.int64)
        ids[0, :len(tokens)] = tokens
        options = ort.SessionOptions()
        options.log_severity_level = 3
        # Optimising the graph takes longer than it saves on a single run.
        options.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
        session = ort.InferenceSession(self.path(models, self.text), options, providers=["CPUExecutionProvider"])
        return pack(session.run(["pooler_output"], {"input_ids": ids})[0])[0]


class SiglipImages:
    def __init__(self, model: Path, use_gpu: bool):
        self.provider, self.warning = "cpu", ""
        if use_gpu:
            try:
                self.session = self._open(model, "CUDAExecutionProvider", {
                    "gpu_mem_limit": GPU_MEMORY_LIMIT, "arena_extend_strategy": "kSameAsRequested"})
                self.provider = "cuda"
            except Exception as error:  # onnxruntime raises its own types, all plain Exceptions
                self.warning = f"CUDA didn't start, using the CPU: {error}"
        if self.provider == "cpu":
            self.session = self._open(model, "CPUExecutionProvider", {})
        self.batch = 16 if self.provider == "cuda" else 8  # the fastest sizes measured; bigger ones only use more memory

    @staticmethod
    def _open(model: Path, provider: str, provider_options: dict):
        import numpy as np
        import onnxruntime as ort

        if provider == "CUDAExecutionProvider":
            ort.preload_dlls(directory="")  # the CUDA libraries installed beside onnxruntime
        options = ort.SessionOptions()
        options.log_severity_level = 3
        session = ort.InferenceSession(model, options, providers=[(provider, provider_options)])
        if session.get_providers()[0] != provider:  # onnxruntime falls back without an error
            raise RuntimeError(f"onnxruntime couldn't load {provider}")
        # A GPU that is out of memory or too old only fails once it has work.
        session.run(["pooler_output"], {"pixel_values": np.zeros((1, 3, 224, 224), np.float32)})
        return session

    @staticmethod
    def load(path: str):
        """The model's own preprocessing: squash to 224x224, bilinear, scaled to -1..1."""
        import numpy as np
        from PIL import Image, ImageOps

        with Image.open(path) as image:
            image = ImageOps.exif_transpose(image).convert("RGB").resize((224, 224), Image.Resampling.BILINEAR)
        return (np.asarray(image, dtype=np.float32) / 127.5 - 1).transpose(2, 0, 1)

    def embed(self, images: list) -> list[bytes]:
        import numpy as np

        return pack(self.session.run(["pooler_output"], {"pixel_values": np.stack(images)})[0])


def pack(vectors) -> list[bytes]:
    """Unit vectors as little-endian float16, so a dot product is the cosine similarity.

    int8 would halve the file, but a few outsized dimensions make its steps coarse enough
    to reorder close results; float16 returns the full-precision ranking."""
    import numpy as np

    vectors = vectors.astype(np.float32)
    vectors /= np.linalg.norm(vectors, axis=1, keepdims=True)
    return [row.tobytes() for row in vectors.astype("<f2")]


def similarities(query: bytes, vectors: list[bytes]) -> list[float]:
    try:
        import numpy as np
    except ImportError:  # the test runner's Python; far too slow for a real library
        unpack = struct.Struct(f"<{len(query) // 2}e").unpack
        wanted = unpack(query)
        return [sum(a * b for a, b in zip(wanted, unpack(v))) for v in vectors]
    matrix = np.frombuffer(b"".join(vectors), dtype="<f2").reshape(len(vectors), -1)
    return (matrix.astype(np.float32) @ np.frombuffer(query, dtype="<f2").astype(np.float32)).tolist()


# --- the GPU runtime -------------------------------------------------------------------------

def gpu_problem() -> str | None:
    """None when an NVIDIA GPU can run the model, otherwise why not. Loads only the driver."""
    try:
        cuda = ctypes.CDLL("libcuda.so.1")
    except OSError:
        return "no NVIDIA driver"
    version, count = ctypes.c_int(), ctypes.c_int()
    if cuda.cuInit(0) != 0 or cuda.cuDeviceGetCount(ctypes.byref(count)) != 0 or count.value < 1:
        return "no usable NVIDIA GPU"
    if cuda.cuDriverGetVersion(ctypes.byref(version)) != 0 or version.value < MIN_CUDA_VERSION:
        return "the NVIDIA driver is older than version 580"
    return None


def restart_on_gpu_runtime(argv: list[str], report: Callable[[dict], None]) -> None:
    """Replace this process with the same command on GPU_DEPENDENCIES. Returns only if it can't."""
    uv = os.environ.get("UV") or shutil.which("uv")
    if not uv:
        report({"event": "warning", "code": "gpu_runtime", "message": "uv not found, using the CPU"})
        return
    run = ["run", "--isolated", "--no-project", "--python", f"{sys.version_info.major}.{sys.version_info.minor}",
           "--exclude-newer", EXCLUDE_NEWER, *(arg for dep in GPU_DEPENDENCIES for arg in ("--with", dep))]
    probe = ["python", "-c", "import onnxruntime"]
    env = {k: v for k, v in os.environ.items() if k != "VIRTUAL_ENV"} | {GPU_ENV_MARKER: "1"}
    # Offline first: once installed, starting it needs no network.
    if subprocess.run([uv, *run[:1], "--offline", *run[1:], *probe], env=env, capture_output=True).returncode != 0:
        report({"event": "gpu_runtime_download"})
        if subprocess.run([uv, *run, *probe], env=env, stdout=subprocess.DEVNULL).returncode != 0:
            report({"event": "warning", "code": "gpu_runtime",
                    "message": "The GPU runtime couldn't be installed, using the CPU"})
            return
    os.execve(uv, [uv, *run[:1], "--offline", *run[1:], "python", str(Path(__file__).resolve()), *argv], env)


# --- the catalog (read only) -----------------------------------------------------------------

@dataclass(frozen=True, slots=True)
class Photo:
    source_id: str
    asset_id: str
    image_key: int  # changes when iCloud has a new thumbnail, i.e. the photo was edited
    cached: tuple[str, ...]  # where its thumbnail may be, best first, relative to the cache


def live_photos(catalog: Path) -> list[Photo]:
    """Every photo and video the index may hold, newest first. Cache keys as in ThumbImageProvider::resolveDiskPath."""
    sql = """
        SELECT a.source_id, a.asset_id, a.key, t.rel_path, c.rel_path, p.rel_path
        FROM (SELECT a.source_id, a.asset_id, a.capture_epoch_ms, a.source_id || '|' || a.asset_id AS composite,
                     COALESCE(NULLIF(m.thumb_checksum, ''), a.source_id || '|' || a.asset_id) AS key
              FROM assets a
              LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id
              WHERE a.source_id = ? AND a.is_deleted = 0 AND a.is_hidden = 0) a
        LEFT JOIN cache_entries t ON t.cache_key = a.key AND t.tier = 'thumb'
        LEFT JOIN cache_entries c ON c.cache_key = a.composite AND c.tier = 'thumb'
        LEFT JOIN cache_entries p ON p.cache_key = a.key AND p.tier = 'preview'
        ORDER BY a.capture_epoch_ms DESC"""
    try:
        with closing(sqlite3.connect(f"{catalog.resolve().as_uri()}?mode=ro", uri=True, timeout=30)) as db:
            return [Photo(source, asset, key_hash(key), tuple(dict.fromkeys(filter(None, paths))))
                    for source, asset, key, *paths in db.execute(sql, (SOURCE,))]
    except sqlite3.Error as error:
        raise IndexFailure("catalog_unavailable", f"Can't read {catalog}: {error}") from error


def key_hash(key: str) -> int:
    return int.from_bytes(hashlib.sha256(key.encode()).digest()[:8], "big", signed=True)


def cached_image(cache: Path, photo: Photo) -> str | None:
    for rel in photo.cached:
        if not os.path.isabs(rel) and ".." not in rel.split("/") and os.path.isfile(path := os.path.join(cache, rel)):
            return path
    return None


# --- the index -------------------------------------------------------------------------------

class Index:
    """<data>/index.db: one row per photo and what built them. Safe to delete at any time."""

    def __init__(self, path: Path, model):
        self.path = path
        self.meta = {"format_version": str(FORMAT_VERSION), "model": model.name, "revision": model.revision,
                     "dim": str(model.dim), "dtype": "float16"}

    def state(self) -> str:
        """ok, missing, or mismatch (another model or version, or not an index at all)."""
        if not self.path.exists():
            return "missing"
        try:
            with closing(self.open()) as db:
                return "ok" if dict(db.execute("SELECT key, value FROM meta")) == self.meta else "mismatch"
        except sqlite3.OperationalError as error:
            if "no such table" in str(error):  # killed before the first transaction, or not ours
                return "mismatch"
            raise
        except sqlite3.DatabaseError:
            return "mismatch"

    def open(self) -> sqlite3.Connection:
        return sqlite3.connect(f"{self.path.resolve().as_uri()}?mode=ro", uri=True, timeout=30)

    def open_for_build(self) -> sqlite3.Connection:
        if self.state() == "mismatch":
            self.remove()
        db = sqlite3.connect(self.path, timeout=30)
        db.execute("PRAGMA page_size = 8192")  # five float16 vectors a page; 4096 wastes a quarter
        db.execute("PRAGMA journal_mode = WAL")  # queries keep working during a build
        db.execute("PRAGMA synchronous = NORMAL")
        with db:
            db.execute("BEGIN")
            db.execute("CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)")
            db.execute("CREATE TABLE IF NOT EXISTS embeddings (source_id TEXT NOT NULL, asset_id TEXT NOT NULL, "
                       "image_key INTEGER NOT NULL, vector BLOB NOT NULL, PRIMARY KEY (source_id, asset_id))")
            db.executemany("INSERT OR IGNORE INTO meta VALUES (?, ?)", self.meta.items())
        return db

    def remove(self) -> None:
        for suffix in ("", "-wal", "-shm"):
            Path(f"{self.path}{suffix}").unlink(missing_ok=True)


def indexed_keys(db: sqlite3.Connection) -> dict[tuple[str, str], int]:
    return {(source, asset): key for source, asset, key in
            db.execute("SELECT source_id, asset_id, image_key FROM embeddings")}


def rank(db: sqlite3.Connection, query: bytes, top: int) -> list[dict]:
    best: list[tuple[float, int]] = []
    rows = db.execute("SELECT rowid, vector FROM embeddings")
    while chunk := rows.fetchmany(8192):
        scores = similarities(query, [vector for _, vector in chunk])
        best = heapq.nlargest(top, [*best, *zip(scores, (-rowid for rowid, _ in chunk))])
    results = []
    for score, negative_rowid in best:
        source, asset = db.execute("SELECT source_id, asset_id FROM embeddings WHERE rowid = ?",
                                   (-negative_rowid,)).fetchone()
        results.append({"source": source, "id": asset, "score": round(score, 6)})
    return results


# --- commands --------------------------------------------------------------------------------

def take_lock(data: Path):
    """Held until the returned file is closed or the process ends, however it ends."""
    lock = (data / "index.lock").open("w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        lock.close()
        raise IndexFailure("locked", "Another build is already running") from None
    return lock


def build(args: argparse.Namespace, model, argv: list[str], report: Callable[[dict], None]) -> None:
    if not (args.data_dir / "catalog.db").is_file():
        raise IndexFailure("catalog_unavailable", f"No catalog in {args.data_dir}")
    if GPU_ENV_MARKER not in os.environ:  # a restart on the GPU runtime is already nice
        os.nice(10)  # the app comes first
    index, models = Index(args.data_dir / "index.db", model), args.data_dir / "models"
    with take_lock(args.data_dir), closing(index.open_for_build()) as db:
        # Before anything that can fail or take long: hidden and deleted photos leave the index.
        photos = live_photos(args.data_dir / "catalog.db")
        known = indexed_keys(db)
        gone = known.keys() - {(p.source_id, p.asset_id) for p in photos}
        with db:
            db.executemany("DELETE FROM embeddings WHERE source_id = ? AND asset_id = ?", gone)

        todo, skipped = [], 0
        for photo in photos:
            if known.get((photo.source_id, photo.asset_id)) != photo.image_key:
                if path := cached_image(args.cache_dir, photo):
                    todo.append((photo.source_id, photo.asset_id, photo.image_key, path))
                else:
                    skipped += 1
        del photos, known
        waiting = len(todo)
        if args.limit is not None:
            del todo[args.limit:]

        if not model.downloaded(models):
            model.download(models, report)
        counts = {"indexed": 0, "failed": 0}
        provider, started = None, time.monotonic()
        if todo:
            use_gpu = not args.cpu and gpu_problem() is None
            if use_gpu and model.gpu_runtime and GPU_ENV_MARKER not in os.environ:
                restart_on_gpu_runtime(argv, report)
                use_gpu = False
            embedder = model.image_embedder(models, use_gpu)

            def embed(images: list) -> list[bytes]:
                nonlocal embedder
                try:
                    return embedder.embed(images)
                except Exception as error:  # e.g. other programs took the GPU's memory
                    if embedder.provider != "cuda":
                        raise
                    report({"event": "warning", "code": "gpu_runtime",
                            "message": f"The GPU failed, using the CPU from here on: {error}"})
                embedder = model.image_embedder(models, False)
                return embedder.embed(images)

            if embedder.warning:
                report({"event": "warning", "code": "gpu_runtime", "message": embedder.warning})
            report({"event": "start", "total": len(todo), "provider": embedder.provider})
            started = time.monotonic()
            for rows, failed in embedded(embedder.load, embed, todo, args.batch or embedder.batch):
                with db:
                    db.executemany("INSERT OR REPLACE INTO embeddings VALUES (?, ?, ?, ?)", rows)
                counts["indexed"] += len(rows)
                counts["failed"] += failed
                provider = embedder.provider
                report({"event": "progress", "done": sum(counts.values()), "total": len(todo),
                        "rate": round(sum(counts.values()) / (time.monotonic() - started), 1), "provider": provider})
        report({"event": "done", **counts, "removed": len(gone), "skipped_no_image": skipped,
                "pending": waiting - counts["indexed"], "provider": provider,
                "seconds": round(time.monotonic() - started, 1)})


def embedded(load_image: Callable, embed: Callable, todo: list[tuple], batch: int) -> Iterator[tuple[list[tuple], int]]:
    """Per batch: its rows for the index, and how many images couldn't be read.

    The next batch is decoded while this one is embedded; no more than that is in memory."""
    def load(path: str):
        try:
            return load_image(path)
        except Exception:  # Pillow raises many types for a damaged file; the next build retries it
            return None

    with ThreadPoolExecutor(min(8, os.cpu_count() or 1)) as pool:
        batches = [todo[i:i + batch] for i in range(0, len(todo), batch)]
        loading = [pool.submit(load, item[3]) for item in batches[0]]
        for i, items in enumerate(batches):
            images = [f.result() for f in loading]
            loading = [pool.submit(load, item[3]) for item in batches[i + 1]] if i + 1 < len(batches) else []
            readable = [(item, image) for item, image in zip(items, images) if image is not None]
            vectors = embed([image for _, image in readable]) if readable else []
            yield [(*item[:3], vector) for (item, _), vector in zip(readable, vectors)], len(items) - len(readable)


def status(args: argparse.Namespace, model) -> dict:
    index = Index(args.data_dir / "index.db", model)
    photos = live_photos(args.data_dir / "catalog.db")
    state, known = index.state(), {}
    if state == "ok":
        with closing(index.open()) as db:
            known = indexed_keys(db)
    stale = [p for p in photos if known.get((p.source_id, p.asset_id)) != p.image_key]
    pending = sum(cached_image(args.cache_dir, p) is not None for p in stale)
    problem = gpu_problem()
    return {
        "index": state,
        "indexed": len(photos) - len(stale),
        "pending": pending,
        "no_image": len(stale) - pending,
        "index_bytes": index.path.stat().st_size if state != "missing" else 0,
        "model": model.name,
        "revision": model.revision,
        "model_downloaded": model.downloaded(args.data_dir / "models"),
        "provider": "cpu" if problem else "cuda",
        "provider_reason": problem or "NVIDIA GPU found",
    }


def query(args: argparse.Namespace, model) -> list[dict]:
    index, models = Index(args.data_dir / "index.db", model), args.data_dir / "models"
    state = index.state()
    if state == "missing":
        raise IndexFailure("index_missing", "There is no image index yet; build it first")
    if state == "mismatch":
        raise IndexFailure("index_mismatch", "The image index is from another version; build it again")
    with closing(index.open()) as db:
        if args.text is not None:
            if not model.downloaded(models):
                raise IndexFailure("model_missing", "The model isn't downloaded; build the index first")
            wanted = model.embed_text(models, args.text)
        db.execute("BEGIN")  # one snapshot: a build may replace or remove rows meanwhile
        if args.text is None:
            wanted = stored_vector(db, args.like)
        return rank(db, wanted, args.top)


def stored_vector(db: sqlite3.Connection, like: str) -> bytes:
    source, _, asset = like.partition(":")
    for key in ((SOURCE, like), (source, asset)):  # an ID may contain a colon itself
        if row := db.execute("SELECT vector FROM embeddings WHERE source_id = ? AND asset_id = ?", key).fetchone():
            return row[0]
    raise IndexFailure("not_indexed", f"{like} is not in the image index")


# --- command line ----------------------------------------------------------------------------

def reporter(as_json: bool) -> Callable[[dict], None]:
    """Prints build events: JSON lines, or short text. Repeating ones at most twice a second."""
    last = 0.0

    def report(event: dict) -> None:
        nonlocal last
        kind = event["event"]
        if kind in ("progress", "download"):
            whole = event.get("done", event.get("done_bytes")) == event.get("total", event.get("total_bytes"))
            if not whole and time.monotonic() - last < (0.5 if as_json else 5):
                return
            last = time.monotonic()
        if as_json:
            print(json.dumps(event), flush=True)
            return
        print({
            "download": "Downloading the model: {done_bytes:,} of {total_bytes:,} bytes",
            "gpu_runtime_download": "Installing the GPU runtime (about 2.4 GB, once)",
            "warning": "{message}",
            "start": "Indexing {total} photos on {provider}",
            "progress": "{done} of {total} ({rate} a second)",
            "done": "Indexed {indexed}, removed {removed}, unreadable {failed}, no cached image {skipped_no_image}",
        }[kind].format(**event), flush=True)
    return report


def positive(value: str) -> int:
    if (number := int(value)) < 1:
        raise ValueError(value)
    return number


def parse(argv: list[str]) -> argparse.Namespace:
    class Parser(argparse.ArgumentParser):
        def error(self, message: str):
            raise IndexFailure("usage", message)

    def xdg(variable: str, default: str) -> Path:  # as QStandardPaths: a relative value doesn't count
        base = os.environ.get(variable, "")
        return (Path(base) if os.path.isabs(base) else Path.home() / default) / "chitra"

    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--data-dir", type=Path, default=xdg("XDG_DATA_HOME", ".local/share"))
    common.add_argument("--cache-dir", type=Path, default=xdg("XDG_CACHE_HOME", ".cache"))
    parser = Parser(prog="chitra_index.py", description="Chitra's local image index")
    commands = parser.add_subparsers(dest="command", required=True, parser_class=Parser)
    command = commands.add_parser("build", parents=[common], help="index photos that aren't yet")
    command.add_argument("--limit", type=positive, help="index at most this many, newest first")
    command.add_argument("--batch", type=positive, help="photos per batch (default: 16 on a GPU, 8 on the CPU)")
    command.add_argument("--cpu", action="store_true", help="don't use the GPU")
    command.add_argument("--json-progress", dest="json", action="store_true")
    command = commands.add_parser("status", parents=[common], help="what is indexed")
    command.add_argument("--json", action="store_true")
    command = commands.add_parser("query", parents=[common], help="photos ranked by similarity")
    what = command.add_mutually_exclusive_group(required=True)
    what.add_argument("--text")
    what.add_argument("--like", metavar="[SOURCE:]ID")
    command.add_argument("--top", type=positive, default=20)
    command.add_argument("--json", action="store_true")
    return parser.parse_args(argv)


def main(argv: list[str], model=None) -> int:
    model = model or Siglip2()
    as_json = "--json" in argv or "--json-progress" in argv
    os.umask(0o077)

    def cancel(*_):
        raise Cancelled

    signal.signal(signal.SIGINT, cancel)
    signal.signal(signal.SIGTERM, cancel)
    try:
        args = parse(argv)
        if args.command == "build":
            build(args, model, argv, reporter(as_json))
        elif args.command == "status":
            result = status(args, model)
            print(json.dumps(result) if as_json else "\n".join(f"{k}: {v}" for k, v in result.items()))
        else:
            result = query(args, model)
            print(json.dumps(result) if as_json
                  else "\n".join(f"{r['score']:.4f}  {r['source']}:{r['id']}" for r in result))
        return 0
    except Cancelled:
        code, message = "cancelled", "Stopped; what was indexed is kept"
    except IndexFailure as failure:
        code, message = failure.code, str(failure)
    except Exception as error:  # the caller reads JSON, not a traceback
        code, message = "internal", f"{type(error).__name__}: {error}"
    if as_json:
        print(json.dumps({"error": {"code": code, "message": message}}), flush=True)
    else:
        print(message, file=sys.stderr)
    return EXIT[code]


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
