#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.12"
# dependencies = [
#   "numpy==2.5.5",
#   "onnxruntime==1.32.0",
#   "pillow==13.0.0",
#   "rapidocr==3.10.1",
#   "sentencepiece==0.2.3",
# ]
# [tool.uv]
# exclude-newer = "2026-12-23T00:00:00Z"
# ///
"""Chitra's local image index (#435, #445): find photos by description, by likeness or by the
text in them.

    uv run --script chitra_index.py build  [--json-progress] [--limit N] [--batch B] [--cpu] [--larger-only]
    uv run --script chitra_index.py status [--json]
    uv run --script chitra_index.py query  [--text TEXT | --like [SOURCE:]ID] [--ocr WORDS] [--top N] [--json]
    uv run --script chitra_index.py text   (ID... | --thumbnail-only) [--json]

Nothing runs this unless the user asks. `build` embeds the thumbnails Chitra has already
cached, then reads the text in photos likely to hold some, into <data>/index.db, a disposable
file beside the catalog, which is only ever read.
The command line, JSON and exit codes are a contract: docs/architecture.md, "Image index".

Imports outside the standard library stay inside the functions that need them, so `status`
is quick and the tests run without the model or its runtime.
"""
from __future__ import annotations

import argparse
from collections import Counter, deque, namedtuple
from collections.abc import Callable, Iterable, Iterator
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, suppress
import ctypes
from dataclasses import dataclass
import fcntl
import hashlib
import heapq
from functools import partial
from itertools import batched, islice
import json
import os
from pathlib import Path
import re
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
SCREENSHOT = 1 << 7  # its bit in assets.media_kinds
# Originals to read text from. Not HEIC, which Pillow can't open, nor RAW: of a DNG it opens a tiny preview.
READABLE_ORIGINALS = (".jpg", ".jpeg", ".png", ".webp", ".tif", ".tiff", ".gif", ".bmp")

# The script's own dependencies are the CPU runtime (380 MB installed). With a usable NVIDIA
# GPU, `build` restarts itself on this set instead (2.4 GB, mostly CUDA libraries), so nobody
# else downloads it. Keep the shared pins equal to the ones above (tests/test_index.py checks).
GPU_DEPENDENCIES = ["numpy==2.5.5", "onnxruntime-gpu[cuda,cudnn]==1.32.0", "pillow==13.0.0",
                    "rapidocr==3.10.1", "sentencepiece==0.2.3"]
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
    "ocr_missing": 17,
    "usage": 64,
    "internal": 70,
    "cancelled": 130,
}


class IndexFailure(Exception):
    def __init__(self, code: str, message: str):
        super().__init__(message)
        self.code = code


class ReadFailed(Exception):
    """One photo's text couldn't be read just now; the next photo's may be."""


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
    # Photos at least this similar to one of these are likely to hold text worth reading. Chosen
    # on 151 pictures of documents, signs, labels and screenshots (all found when they hold ten
    # words or more) and 1,100 ordinary photos (13% chosen, a third of those with any text).
    text_prompts = ("a screenshot", "a document", "a page of text", "a receipt", "a sign with text",
                    "a poster with text", "a whiteboard with writing", "a book page", "a menu",
                    "a product label with text", "a presentation slide", "a ticket",
                    "a photo with a lot of text", "a handwritten note")
    text_threshold = 0.07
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

    def embed_texts(self, models: Path, texts: Iterable[str]) -> list[bytes]:
        """Always on the CPU: one short text takes 40 ms there, and starting CUDA takes longer."""
        import numpy as np
        import onnxruntime as ort
        import sentencepiece

        tokenizer = sentencepiece.SentencePieceProcessor(model_file=str(self.path(models, self.tokenizer)))
        options = ort.SessionOptions()
        options.log_severity_level = 3
        # Optimising the graph takes longer than it saves on a single run.
        options.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
        session = ort.InferenceSession(self.path(models, self.text), options, providers=["CPUExecutionProvider"])
        vectors = []
        for text in texts:
            # The model was trained on lowercase text, ending in <eos> (1) and padded with <pad> (0).
            tokens = [*tokenizer.encode(text.lower())[:self.text_tokens - 1], 1]
            ids = np.zeros((1, self.text_tokens), dtype=np.int64)
            ids[0, :len(tokens)] = tokens
            vectors += pack(session.run(["pooler_output"], {"input_ids": ids})[0])
        return vectors


class SiglipImages:
    def __init__(self, model: Path, use_gpu: bool):
        self.provider, self.warning = "cpu", ""
        if use_gpu:
            try:
                self.session = self._open(model, "CUDAExecutionProvider", {
                    "gpu_mem_limit": GPU_MEMORY_LIMIT, "arena_extend_strategy": "kSameAsRequested"})
                self.provider = "cuda"
            except Exception as error:  # onnxruntime raises its own types, all plain Exceptions
                self.warning = f"CUDA didn't start, using the CPU: {last_line(error)}"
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


class PpOcr:
    """PP-OCRv6 small (Apache 2.0) through RapidOCR, whose package brings the model files.

    Reads Latin scripts, Chinese and Japanese. Its alphabet has no Cyrillic, Korean, Arabic or
    Thai, among others."""

    name = "pp-ocrv6-small"
    files = {
        "PP-OCRv6_det_small.onnx": "090f04abcd9d9a7498bc4ebf677e4cb9bdce1fe4197ddb7e529f1ef44e1ff94f",
        "PP-OCRv6_rec_small.onnx": "6f327246b50388f3c176ae304bd95767ea6dc0c9ae92153ef8cbe210b3c14884",
        "ch_ppocr_mobile_v2.0_cls_mobile.onnx": "e47acedf663230f8863ff1ab0e64dd2d82b838fceb5957146dab185a89d6215c",
    }

    def reader(self, use_gpu: bool) -> TextReader:
        return TextReader(self.files, use_gpu)


class TextReader:
    long_side = 2048  # of the medium size; RapidOCR shrinks anything larger than 2000 itself

    def __init__(self, files: dict[str, str], use_gpu: bool):
        import numpy as np
        import onnxruntime as ort
        import rapidocr

        for name, sha256 in files.items():
            if hashlib.sha256((Path(rapidocr.__file__).parent / "models" / name).read_bytes()).hexdigest() != sha256:
                raise RuntimeError(f"{name} is not the expected model")
        ort.set_default_logger_severity(3)
        self.provider, self.warning = "cpu", ""
        options = {"Global.log_level": "critical"}
        if use_gpu:
            ort.preload_dlls(directory="")
            cuda = "EngineConfig.onnxruntime.cuda_ep_cfg"
            try:
                self.engine = rapidocr.RapidOCR(params=options | {
                    "EngineConfig.onnxruntime.use_cuda": True,
                    # The default times every algorithm for each new image size.
                    f"{cuda}.cudnn_conv_algo_search": "HEURISTIC",
                    f"{cuda}.arena_extend_strategy": "kSameAsRequested",
                    f"{cuda}.gpu_mem_limit": GPU_MEMORY_LIMIT})
                self.engine(np.zeros((64, 64, 3), np.uint8))
                if self.engine.text_det.session.session.get_providers()[0] != "CUDAExecutionProvider":
                    raise RuntimeError("onnxruntime couldn't load CUDAExecutionProvider")
                self.provider = "cuda"
            except Exception as error:
                self.warning = f"CUDA didn't start, using the CPU: {last_line(error)}"
        if self.provider == "cpu":
            self.engine = rapidocr.RapidOCR(params=options)

    @classmethod
    def load(cls, path: str):
        """The picture as RapidOCR takes it: blue, green, red. A cached medium can be a full-size original."""
        import numpy as np
        from PIL import Image, ImageOps

        with Image.open(path) as image:
            if (scale := cls.long_side / max(image.size)) < 1:
                size = [max(1, round(side * scale)) for side in image.size]
                image.draft(None, size)  # a JPEG is decoded at a fraction of its size
                image.thumbnail(size)
            return np.asarray(ImageOps.exif_transpose(image).convert("RGB"))[:, :, ::-1].copy()

    @staticmethod
    def size(image) -> tuple[int, int]:
        return image.shape[1], image.shape[0]

    def read(self, image) -> list[str]:
        """The lines of text, top to bottom."""
        from rapidocr.inference_engine.onnxruntime.main import ONNXRuntimeError

        try:
            return list(self.engine(image).txts or ())
        except Exception as error:
            if self.provider == "cuda" and isinstance(error, ONNXRuntimeError):
                raise  # the CPU may manage
            raise ReadFailed(str(error)) from error


def last_line(error: Exception) -> str:
    return (str(error).strip().splitlines() or [type(error).__name__])[-1]  # RapidOCR's hold a traceback


class Session:
    """A model that starts on the GPU when it may, and moves to the CPU for good if that fails."""

    def __init__(self, start: Callable[[bool], object], use_gpu: bool, report: Callable[[dict], None]):
        self.start, self.report = start, report
        self.model = start(use_gpu)
        if self.model.warning:
            report({"event": "warning", "code": "gpu_runtime", "message": self.model.warning})

    @property
    def provider(self) -> str:
        return self.model.provider

    def run(self, method: str, *args):
        try:
            return getattr(self.model, method)(*args)
        except ReadFailed:
            raise
        except Exception as error:  # e.g. other programs took the GPU's memory
            if self.provider != "cuda":
                raise
            self.report({"event": "warning", "code": "gpu_runtime",
                         "message": f"The GPU failed, using the CPU from here on: {last_line(error)}"})
        self.model = self.start(False)
        return getattr(self.model, method)(*args)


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

class ImageFile(namedtuple("ImageFile", "rendition key path")):
    """An image to read text from. rendition: medium, original or thumb. key: what the first two are
    cached under, to tell when the photo has another one."""

    def fingerprint(self) -> str | None:
        """Differs once the file is downloaded again. None when it has left the cache."""
        try:
            info = os.stat(self.path)
        except OSError:
            return None
        return f"{self.key}|{info.st_size}|{info.st_mtime_ns}"


@dataclass(frozen=True, slots=True)
class Photo:
    source_id: str
    asset_id: str
    image_key: int  # changes when iCloud has a new thumbnail, i.e. the photo was edited
    screenshot: bool
    # Where its images may be, best first, relative to the cache.
    thumbs: tuple[str, ...]
    previews: tuple[str, ...]
    larger: tuple[ImageFile, ...]
    larger_keys: tuple[str, ...]  # the keys those may have now, cached or not

    @property
    def id(self) -> tuple[str, str]:
        return self.source_id, self.asset_id


def live_photos(catalog: Path) -> list[Photo]:
    """Every photo and video the index may hold, newest first. Cache keys as in CacheManager::lookupKeys."""
    sql = """
        SELECT a.source_id, a.asset_id, a.key, a.media_kinds, a.edited_checksum, a.composite, a.original,
               t.rel_path, c.rel_path, p.rel_path, d.rel_path, e.rel_path, o.rel_path, q.rel_path
        FROM (SELECT a.source_id, a.asset_id, a.capture_epoch_ms, a.media_kinds, a.edited_checksum,
                     a.source_id || '|' || a.asset_id AS composite,
                     COALESCE(NULLIF(m.thumb_checksum, ''), a.source_id || '|' || a.asset_id) AS key,
                     -- The app, too, shows a cached original when there is no medium. NULL: not this photo's.
                     CASE WHEN a.has_adjustments = 0 AND COALESCE(m.item_type, 'image') != 'video'
                          THEN COALESCE(m.original_checksum, '') END AS original
              FROM assets a
              LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id
              WHERE a.source_id = ? AND a.is_deleted = 0 AND a.is_hidden = 0) a
        LEFT JOIN cache_entries t ON t.cache_key = a.key AND t.tier = 'thumb'
        LEFT JOIN cache_entries c ON c.cache_key = a.composite AND c.tier = 'thumb'
        LEFT JOIN cache_entries p ON p.cache_key = a.key AND p.tier = 'preview'
        LEFT JOIN cache_entries d ON d.cache_key = a.edited_checksum AND d.tier = 'display'
        LEFT JOIN cache_entries e ON e.cache_key = a.composite AND e.tier = 'display'
        LEFT JOIN cache_entries o ON o.cache_key = a.original AND o.tier = 'original'
        LEFT JOIN cache_entries q ON q.cache_key = a.composite AND q.tier = 'original' AND a.original IS NOT NULL
        ORDER BY a.capture_epoch_ms DESC"""

    def photo(source, asset, key, kinds, edited, composite, original, thumb, own_thumb, preview,
              medium, own_medium, original_file, own_original) -> Photo:
        larger = [("medium", edited, medium), ("medium", composite, own_medium)]
        if original is not None:
            larger += [("original", original and f"original:{original}", original_file),
                       ("original", f"original:{composite}", own_original)]
        return Photo(source, asset, key_hash(key), bool(kinds & SCREENSHOT), some(thumb, own_thumb), some(preview),
                     tuple(ImageFile(*file) for file in larger if file[2]), some(*(key for _, key, _ in larger)))

    try:
        with closing(sqlite3.connect(f"{catalog.resolve().as_uri()}?mode=ro", uri=True, timeout=30)) as db:
            return [photo(*row) for row in db.execute(sql, (SOURCE,))]
    except sqlite3.Error as error:
        raise IndexFailure("catalog_unavailable", f"Can't read {catalog}: {error}") from error


def some(*paths: str | None) -> tuple[str, ...]:
    return tuple(dict.fromkeys(filter(None, paths)))


def key_hash(key: str) -> int:
    return int.from_bytes(hashlib.sha256(key.encode()).digest()[:8], "big", signed=True)


def cached_image(cache: Path, paths: tuple[str, ...]) -> str | None:
    for rel in paths:
        if not os.path.isabs(rel) and ".." not in rel.split("/") and os.path.isfile(path := os.path.join(cache, rel)):
            return path
    return None


def larger_images(cache: Path, photo: Photo) -> list[ImageFile]:
    """What is cached of its medium size and, unless it was edited, its original; best first."""
    files = []
    for file in photo.larger:
        if file.rendition == "original" and not file.path.lower().endswith(READABLE_ORIGINALS):
            continue
        if path := cached_image(cache, (file.path,)):
            files.append(file._replace(path=path))
    return files


# --- the index -------------------------------------------------------------------------------

# Text in photos (#445): what was decided for each photo, and what was read, by ocr.id.
# state: read, skipped (unlikely to hold text), failed (no readable image) or waiting (to be read).
# rendition: what it was read from: medium, original or thumb. medium_key is the ImageFile.key of the first two.
# bad_medium: the fingerprints, one a line, of those (originals too) that couldn't be decoded, so that they
# aren't tried again.
OCR_TABLE = """CREATE TABLE ocr (id INTEGER PRIMARY KEY, source_id TEXT NOT NULL, asset_id TEXT NOT NULL,
    state TEXT NOT NULL, image_key INTEGER NOT NULL, rule TEXT NOT NULL, model TEXT, rendition TEXT, medium_key TEXT,
    width INTEGER, height INTEGER, bad_medium TEXT, UNIQUE (source_id, asset_id))"""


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
                return "ok" if self.meta.items() <= dict(db.execute("SELECT key, value FROM meta")).items() else "mismatch"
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
            if db.execute("SELECT sql FROM sqlite_schema WHERE name = 'ocr'").fetchone() != (OCR_TABLE,):
                db.execute("DROP TABLE IF EXISTS ocr")
                db.execute("DROP TABLE IF EXISTS ocr_text")
                db.execute("DELETE FROM meta WHERE key = 'ocr'")
                db.execute(OCR_TABLE)
                db.execute("CREATE VIRTUAL TABLE ocr_text USING "
                           "fts5(text, tokenize = 'unicode61 remove_diacritics 2', prefix = '2 3')")
            db.executemany("INSERT OR IGNORE INTO meta VALUES (?, ?)", self.meta.items())
        return db

    def remove(self) -> None:
        for suffix in ("", "-wal", "-shm"):
            Path(f"{self.path}{suffix}").unlink(missing_ok=True)


def indexed_keys(db: sqlite3.Connection) -> dict[tuple[str, str], int]:
    return {(source, asset): key for source, asset, key in
            db.execute("SELECT source_id, asset_id, image_key FROM embeddings")}


OcrRow = namedtuple("OcrRow", "id state image_key rule model rendition medium_key bad_medium")


def ocr_rows(db: sqlite3.Connection) -> dict[tuple[str, str], OcrRow]:
    return {(source, asset): OcrRow(*row) for source, asset, *row in
            db.execute("SELECT source_id, asset_id, id, state, image_key, rule, model, rendition, medium_key, bad_medium "
                       "FROM ocr")}


def outdated(row: OcrRow, photo: Photo) -> bool:
    """The photo was edited since: what is known about its text is about another picture."""
    return row.image_key != photo.image_key or bool(row.medium_key and row.medium_key not in photo.larger_keys)


def undecided(row: OcrRow | None, photo: Photo, rule: str) -> bool:
    """Whether to read it is still to be decided. iCloud's word that it is a screenshot can come later."""
    return row is None or row.rule != rule or (row.state == "skipped" and photo.screenshot)


def improvable(row: OcrRow) -> bool:
    """Read from a thumbnail only, and a medium size may do better: none was tried in vain. (An
    original may have been: that says nothing about the medium.)"""
    return row.state == "read" and row.rendition == "thumb" \
        and all(bad.startswith("original:") for bad in (row.bad_medium or "").splitlines())


def has_ocr(db: sqlite3.Connection) -> bool:
    """False for an index from before #445, or whose build hasn't got to the text yet."""
    return db.execute("SELECT 1 FROM meta WHERE key = 'ocr'").fetchone() is not None


def fts_query(words: str) -> str | None:
    """All words must appear, each at the start of a word; "quoted words" as they stand."""
    terms = []
    for phrase, word in re.findall(r'"([^"]*)"?|([^\s"]+)', words):
        if any(c.isalnum() for c in phrase or word):
            terms.append(f'"{phrase}"' if phrase else f'"{word}"*')
    return " AND ".join(terms) or None


OCR_MATCHES = "FROM ocr_text JOIN ocr o ON o.id = ocr_text.rowid"


def ocr_matches(db: sqlite3.Connection, match: str) -> list[dict]:
    """Every photo whose text matches, best match first, each with the text around it."""
    return [{"source": source, "id": asset, "ocr": " ".join(snippet.split())} for source, asset, snippet in
            db.execute(f"SELECT o.source_id, o.asset_id, snippet(ocr_text, 0, '', '', '…', 16) {OCR_MATCHES} "
                       "WHERE ocr_text MATCH ? ORDER BY ocr_text.rank, o.id", (match,))]


def rank(db: sqlite3.Connection, query: bytes, top: int, match: str | None = None) -> list[dict]:
    best: list[tuple[float, int]] = []
    rows = (db.execute("SELECT rowid, vector FROM embeddings") if match is None else
            db.execute(f"SELECT e.rowid, e.vector {OCR_MATCHES} JOIN embeddings e ON e.source_id = o.source_id "
                       "AND e.asset_id = o.asset_id WHERE ocr_text MATCH ?", (match,)))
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


def build(args: argparse.Namespace, model, ocr, argv: list[str], report: Callable[[dict], None]) -> None:
    if not (args.data_dir / "catalog.db").is_file():
        raise IndexFailure("catalog_unavailable", f"No catalog in {args.data_dir}")
    if GPU_ENV_MARKER not in os.environ:  # a restart on the GPU runtime is already nice
        os.nice(10)  # the app comes first
    index, models = Index(args.data_dir / "index.db", model), args.data_dir / "models"
    with take_lock(args.data_dir), closing(index.open_for_build()) as db:
        # Before anything that can fail or take long: hidden and deleted photos leave the index, and
        # so does the text of edited ones.
        photos = live_photos(args.data_dir / "catalog.db")
        known = indexed_keys(db)
        texts = ocr_rows(db)
        gone = (known.keys() | texts.keys()) - {p.id for p in photos}
        edited = {p.id for p in photos if (row := texts.get(p.id)) and outdated(row, p)}
        forget = [(row.id,) for photo_id, row in texts.items() if photo_id in gone or photo_id in edited]
        with db:
            db.executemany("DELETE FROM embeddings WHERE source_id = ? AND asset_id = ?", gone)
            db.executemany("DELETE FROM ocr_text WHERE rowid = ?", forget)
            db.executemany("DELETE FROM ocr WHERE id = ?", forget)

        todo, skipped = [], 0
        for photo in () if args.larger_only else photos:
            if known.get(photo.id) != photo.image_key:
                if path := cached_image(args.cache_dir, photo.thumbs + photo.previews):
                    todo.append((photo, path))
                else:
                    skipped += 1
        del known, texts

        if not args.larger_only and not model.downloaded(models):
            model.download(models, report)
        use_gpu = not args.cpu and gpu_problem() is None

        def may_use_gpu() -> bool:
            """Asked when there is work for it: this may restart the build on the GPU runtime."""
            nonlocal use_gpu
            if use_gpu and model.gpu_runtime and GPU_ENV_MARKER not in os.environ:
                restart_on_gpu_runtime(argv, report)
                use_gpu = False
            return use_gpu

        done = embed_photos(db, model, models, todo, args, may_use_gpu, report)
        done |= {"removed": len(gone), "skipped_no_image": skipped, "pending": len(todo) - done["indexed"]}
        done["text"] = read_text(db, model, models, ocr, photos, args, may_use_gpu, report)
        report({"event": "done", **done})


def embed_photos(db: sqlite3.Connection, model, models: Path, todo: list[tuple[Photo, str]], args: argparse.Namespace,
                 may_use_gpu: Callable[[], bool], report: Callable[[dict], None]) -> dict:
    todo = todo[:args.limit]
    counts, provider, started = {"indexed": 0, "failed": 0}, None, time.monotonic()
    if todo:
        session = Session(lambda gpu: model.image_embedder(models, gpu), may_use_gpu(), report)
        batch = args.batch or session.model.batch
        report({"event": "start", "stage": "images", "total": len(todo), "provider": session.provider})
        started = time.monotonic()
        for items in batched(decoded(session.model.load, todo, 2 * batch), batch):
            readable = [(photo, image) for (photo, _), image in items if image is not None]
            vectors = session.run("embed", [image for _, image in readable]) if readable else []
            with db:
                db.executemany("INSERT OR REPLACE INTO embeddings VALUES (?, ?, ?, ?)",
                               [(*photo.id, photo.image_key, vector) for (photo, _), vector in zip(readable, vectors)])
            counts["indexed"] += len(readable)
            counts["failed"] += len(items) - len(readable)
            provider = session.provider
            report(progress("images", sum(counts.values()), len(todo), started, provider))
    return {**counts, "provider": provider, "seconds": round(time.monotonic() - started, 1)}


def progress(stage: str, done: int, total: int, started: float, provider: str) -> dict:
    return {"event": "progress", "stage": stage, "done": done, "total": total,
            "rate": round(done / (time.monotonic() - started), 1), "provider": provider}


def decoded(load: Callable, items: Iterable[tuple], ahead: int) -> Iterator[tuple[tuple, object]]:
    """Each item with what `load` makes of its last element, None when that fails.

    `ahead` images are decoded while the caller works; no more than that are in memory."""
    def attempt(source):
        try:
            return load(source)
        except Exception:  # Pillow raises many types for a damaged file
            return None

    with ThreadPoolExecutor(min(8, os.cpu_count() or 1)) as pool:
        items = iter(items)
        loading = deque((item, pool.submit(attempt, item[-1])) for item in islice(items, ahead))
        while loading:
            item, image = loading.popleft()
            loading.extend((item, pool.submit(attempt, item[-1])) for item in islice(items, 1))
            yield item, image.result()


def read_text(db: sqlite3.Connection, model, models: Path, ocr, photos: list[Photo], args: argparse.Namespace,
              may_use_gpu: Callable[[], bool], report: Callable[[dict], None]) -> dict:
    if not args.larger_only:
        choose_for_text(db, model, models, photos)
    todo, rows = [], ocr_rows(db)
    for photo in photos:
        row = rows.get(photo.id)
        if row is None or row.state == "skipped":
            continue
        if args.larger_only and row.rendition != "thumb":
            continue
        again = row.state == "waiting" or (row.state == "read" and row.model != ocr.name)
        bad = (row.bad_medium or "").split("\n")
        # Of the kind it was read from, only a file that comes before that one is better, also when that one has
        # left the cache since. An original is as good as a medium.
        better = photo.larger_keys
        if not again and row.medium_key in better:
            better = better[:better.index(row.medium_key)]
        files = [file for file in larger_images(args.cache_dir, photo)
                 if (again or row.rendition in (None, "thumb") or (row.rendition == file.rendition and file.key in better))
                 and (fingerprint := file.fingerprint()) and fingerprint not in bad]
        if again and (path := cached_image(args.cache_dir, photo.thumbs)):  # a preview is too small
            files.append(ImageFile("thumb", None, path))
        if files:
            todo.append((row, files))
    del rows
    todo = todo[:args.limit]

    counts, provider, started = Counter(), None, time.monotonic()
    if todo:
        session = Session(ocr.reader, may_use_gpu(), report)
        report({"event": "start", "stage": "text", "total": len(todo), "provider": session.provider})
        started = time.monotonic()
        # Decoding is much quicker than reading, so two at hand are enough.
        for (row, _), (file, image, bad, damaged) in decoded(partial(first_readable, session.model.load), todo, 2):
            lines = None
            if file:
                with suppress(ReadFailed):  # left as it is, for the next build
                    lines = session.run("read", image)
            with db:
                if bad:
                    db.execute("UPDATE ocr SET bad_medium = ? WHERE id = ?", ("\n".join(filter(None, [row.bad_medium, *bad])), row.id))
                if lines is not None:
                    db.execute("UPDATE ocr SET state = 'read', model = ?, rendition = ?, medium_key = ?, width = ?, "
                               "height = ? WHERE id = ?",
                               (ocr.name, file.rendition, file.key, *session.model.size(image), row.id))
                    db.execute("DELETE FROM ocr_text WHERE rowid = ?", (row.id,))
                    db.execute("INSERT INTO ocr_text (rowid, text) VALUES (?, ?)", (row.id, "\n".join(lines)))
                elif damaged and row.state == "waiting":
                    db.execute("UPDATE ocr SET state = 'failed' WHERE id = ?", (row.id,))
            counts["failed" if lines is None else "read"] += 1
            provider = session.provider
            report(progress("text", counts.total(), len(todo), started, provider))
    rows = ocr_rows(db).values()
    states = Counter(row.state for row in rows)
    return {"read": counts["read"], "failed": counts["failed"], "skipped": states["skipped"],
            "waiting": states["waiting"], "thumbnail_only": sum(map(improvable, rows)), "provider": provider, "seconds": round(time.monotonic() - started, 1)}


def first_readable(load: Callable, files: list[ImageFile]) -> tuple[ImageFile | None, object, list[str], bool]:
    """The first file that can be decoded and its image, the fingerprints of larger ones that can't,
    and whether every file is damaged."""
    bad, damaged = [], True
    for file in files:
        try:
            return file, load(file.path), bad, False
        except FileNotFoundError:  # it left the cache just now: as if it had never been there
            damaged = False
        except Exception as error:
            if isinstance(error, MemoryError) or getattr(error, "errno", None):
                return None, None, bad, False
            if file.rendition != "thumb" and (fingerprint := file.fingerprint()):
                bad.append(fingerprint)
    return None, None, bad, damaged


def text_rule(model) -> str:
    """Changes with anything that decides which photos are read, so that they are all looked at again."""
    rule = json.dumps([model.name, model.text_prompts, model.text_threshold])
    return hashlib.sha256(rule.encode()).hexdigest()[:12]


def choose_for_text(db: sqlite3.Connection, model, models: Path, photos: list[Photo]) -> None:
    """Decide for each new photo whether to read it: skipped, or waiting."""
    rule, rows, prompts = text_rule(model), ocr_rows(db), None
    new = [p for p in photos if undecided(rows.get(p.id), p, rule)]
    for chunk in batched(new, 1000):
        vectors = {}
        for photo in chunk:
            if row := db.execute("SELECT vector FROM embeddings WHERE source_id = ? AND asset_id = ? AND image_key = ?",
                                 (*photo.id, photo.image_key)).fetchone():
                vectors[photo.id] = row[0]
        if vectors and prompts is None:
            prompts = model.embed_texts(models, model.text_prompts)
        scores = {}
        if vectors:
            scores = dict(zip(vectors, map(max, zip(*(similarities(p, [*vectors.values()]) for p in prompts)))))
        with db:
            for photo in chunk:
                old = rows.get(photo.id)
                if photo.screenshot or scores.get(photo.id, -1) >= model.text_threshold:
                    state = old.state if old and old.state != "skipped" else "waiting"
                elif photo.id in scores:
                    state = "skipped"
                    if old:
                        db.execute("DELETE FROM ocr_text WHERE rowid = ?", (old.id,))
                        db.execute("DELETE FROM ocr WHERE id = ?", (old.id,))
                else:
                    continue  # not indexed yet, so there is nothing to go by
                db.execute("INSERT INTO ocr (source_id, asset_id, state, image_key, rule) VALUES (?, ?, ?, ?, ?) "
                           "ON CONFLICT (source_id, asset_id) DO UPDATE SET state = excluded.state, "
                           "rule = excluded.rule", (*photo.id, state, photo.image_key, rule))
    with db:
        db.execute("INSERT OR IGNORE INTO meta VALUES ('ocr', '1')")  # from here on, no match means no match


def status(args: argparse.Namespace, model, ocr) -> dict:
    index = Index(args.data_dir / "index.db", model)
    photos = live_photos(args.data_dir / "catalog.db")
    state, known, texts = index.state(), {}, {}
    if state == "ok":
        with closing(index.open()) as db:
            known = indexed_keys(db)
            if has_ocr(db):
                texts = ocr_rows(db)
    stale = [p for p in photos if known.get(p.id) != p.image_key]
    pending = sum(cached_image(args.cache_dir, p.thumbs + p.previews) is not None for p in stale)
    text, rule = Counter(), text_rule(model)
    for photo in photos:
        row = texts.get(photo.id)
        if not undecided(row, photo, rule) and not outdated(row, photo) and row.state != "waiting" \
                and (row.state != "read" or row.model == ocr.name):
            text[row.state] += 1
            text["thumbnail_only"] += improvable(row)
        else:
            text["waiting"] += 1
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
        "text": {key: text[key] for key in ("read", "skipped", "failed", "waiting", "thumbnail_only")},
        "text_model": ocr.name,
    }


def open_index(args: argparse.Namespace, model) -> sqlite3.Connection:
    index = Index(args.data_dir / "index.db", model)
    state = index.state()
    if state == "missing":
        raise IndexFailure("index_missing", "There is no image index yet; build it first")
    if state == "mismatch":
        raise IndexFailure("index_mismatch", "The image index is from another version; build it again")
    return index.open()


def need_ocr(db: sqlite3.Connection) -> None:
    if not has_ocr(db):
        raise IndexFailure("ocr_missing", "The text in photos hasn't been read yet; build the index again")


def query(args: argparse.Namespace, model) -> list[dict]:
    match = None
    if args.ocr is not None and (match := fts_query(args.ocr)) is None:
        raise IndexFailure("usage", "--ocr needs a word to look for")
    if args.text is None and args.like is None and match is None:
        raise IndexFailure("usage", "give --text, --like or --ocr")
    models = args.data_dir / "models"
    with closing(open_index(args, model)) as db:
        if args.text is not None:
            if not model.downloaded(models):
                raise IndexFailure("model_missing", "The model isn't downloaded; build the index first")
            wanted = model.embed_texts(models, [args.text])[0]
        db.execute("BEGIN")  # one snapshot: a build may replace or remove rows meanwhile
        if match:
            need_ocr(db)
        if args.text is None and args.like is None:
            return ocr_matches(db, match)[:args.top]
        if args.text is None:
            wanted = stored_vector(db, args.like)
        ranked = rank(db, wanted, args.top or 20, match)
        if match:
            snippets = {(m["source"], m["id"]): m["ocr"] for m in ocr_matches(db, match)}
            for result in ranked:
                result["ocr"] = snippets[result["source"], result["id"]]
        return ranked


def text(args: argparse.Namespace, model) -> list[dict]:
    """What was read in these photos, or which photos were read from a thumbnail only."""
    columns = "o.source_id, o.asset_id, o.state, o.rendition, o.width, o.height"
    with closing(open_index(args, model)) as db:
        db.execute("BEGIN")
        need_ocr(db)
        if args.thumbnail_only:
            sizes = {row_id: size for row_id, *size in db.execute("SELECT id, width, height FROM ocr")}
            rows = ocr_rows(db)
            return [dict(zip(("source", "id", "width", "height"), (*photo.id, *sizes[row.id])))
                    for photo in live_photos(args.data_dir / "catalog.db")
                    if (row := rows.get(photo.id)) and improvable(row) and not outdated(row, photo)]
        results = []
        for wanted in args.ids:
            source, _, asset = wanted.partition(":")
            for key in ((SOURCE, wanted), (source, asset)):  # an ID may contain a colon itself
                if row := db.execute(f"SELECT {columns}, t.text FROM ocr o LEFT JOIN ocr_text t ON t.rowid = o.id "
                                     "WHERE o.source_id = ? AND o.asset_id = ?", key).fetchone():
                    break
            else:
                row = (*((SOURCE, wanted) if source != SOURCE else (source, asset)), None, None, None, None, None)
            results.append(dict(zip(("source", "id", "state", "rendition", "width", "height", "text"), row)))
        return results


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
            "start": "Indexing {total} photos on {provider}" if event.get("stage") == "images"
                     else "Reading the text in {total} photos on {provider}",
            "progress": "{done} of {total} ({rate} a second)",
            "done": "Indexed {indexed}, removed {removed}, unreadable {failed}, no cached image {skipped_no_image}; "
                    "read the text in {text[read]}",
        }[kind].format(**event), flush=True)
    return report


def printable(value) -> str:
    """What is written in a photo must not control the terminal."""
    return "".join(c if c.isprintable() else " " for c in str(value))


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
    command.add_argument("--larger-only", action="store_true",
                         help="only read text again where a larger image is cached now, and index nothing new")
    command.add_argument("--cpu", action="store_true", help="don't use the GPU")
    command.add_argument("--json-progress", dest="json", action="store_true")
    command = commands.add_parser("status", parents=[common], help="what is indexed")
    command.add_argument("--json", action="store_true")
    command = commands.add_parser("query", parents=[common], help="photos ranked by similarity")
    what = command.add_mutually_exclusive_group()
    what.add_argument("--text")
    what.add_argument("--like", metavar="[SOURCE:]ID")
    command.add_argument("--ocr", metavar="WORDS", help="only photos with these words in them")
    command.add_argument("--top", type=positive, help="default: 20, or all with only --ocr")
    command.add_argument("--json", action="store_true")
    command = commands.add_parser("text", parents=[common], help="the text read in photos")
    what = command.add_mutually_exclusive_group(required=True)
    what.add_argument("ids", nargs="*", metavar="[SOURCE:]ID", default=[])
    what.add_argument("--thumbnail-only", action="store_true", help="list photos that a larger image could improve, newest first")
    command.add_argument("--json", action="store_true")
    return parser.parse_args(argv)


def main(argv: list[str], model=None, ocr=None) -> int:
    model, ocr = model or Siglip2(), ocr or PpOcr()
    as_json = "--json" in argv or "--json-progress" in argv
    os.umask(0o077)

    def cancel(*_):
        raise Cancelled

    signal.signal(signal.SIGINT, cancel)
    signal.signal(signal.SIGTERM, cancel)
    try:
        args = parse(argv)
        if args.command == "build":
            build(args, model, ocr, argv, reporter(as_json))
        elif args.command == "status":
            result = status(args, model, ocr)
            print(json.dumps(result) if as_json else "\n".join(f"{k}: {v}" for k, v in result.items()))
        else:
            result = (query if args.command == "query" else text)(args, model)
            print(json.dumps(result) if as_json else "\n".join(
                "  ".join(printable(value) for value in row.values() if value is not None) for row in result))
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
