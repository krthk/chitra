#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.12"
# dependencies = [
#   "numpy==2.5.5",
#   "onnxruntime==1.32.0",
#   "opencv-python-headless==5.1.0.95",
#   "pillow==13.0.0",
#   "rapidocr==3.10.1",
#   "sentencepiece==0.2.3",
# ]
# [tool.uv]
# exclude-newer = "2026-12-23T00:00:00Z"
# ///
"""Chitra's local image index (#435, #445, #446): find photos by description, by likeness, by the
text in them or by who is in them.

    uv run --script chitra_index.py build  [--json-progress] [--limit N] [--batch B] [--cpu] [--photo ID]...
    uv run --script chitra_index.py status [--json]
    uv run --script chitra_index.py query  [--text TEXT | --like [SOURCE:]ID] [--ocr WORDS]
                                                 [--person NAME [--min-person SCORE]] [--top N] [--json]
    uv run --script chitra_index.py embed  --text TEXT [--json]
    uv run --script chitra_index.py text   ID... [--json]
    uv run --script chitra_index.py larger (medium | thumb) [--json]
    uv run --script chitra_index.py people [--json]

Nothing runs this unless the user asks. `build` embeds the thumbnails Chitra has already
cached, reads the text in photos likely to hold some, then finds the faces in all of them, into
<data>/index.db, a disposable file beside the catalog, which is only ever read.
The command line, JSON and exit codes are a contract: docs/architecture.md, "Image index".

Imports outside the standard library stay inside the functions that need them, so `status`
is quick and the tests run without the model or its runtime.
"""
from __future__ import annotations

import argparse
from base64 import b64encode
from collections import Counter, deque, namedtuple
from collections.abc import Callable, Iterable, Iterator
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, suppress
import ctypes
from dataclasses import dataclass
from datetime import date
import fcntl
import hashlib
import heapq
from functools import partial
from itertools import batched, chain, islice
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
import unicodedata
import urllib.request

FORMAT_VERSION = 1  # the app reads the index too: src/indexreader.cpp has this and the model below
SOURCE = "icloud"
VIDEO, SCREENSHOT = 1 << 0, 1 << 7  # their bits in assets.media_kinds
# Originals to read text and faces from. Not HEIC, which Pillow can't open, nor RAW: of a DNG it opens a tiny preview.
READABLE_ORIGINALS = (".jpg", ".jpeg", ".png", ".webp", ".tif", ".tiff", ".gif", ".bmp")

# The script's own dependencies are the CPU runtime (380 MB installed). With a usable NVIDIA
# GPU, `build` restarts itself on this set instead (2.4 GB, mostly CUDA libraries), so nobody
# else downloads it. Keep the shared pins equal to the ones above (tests/test_index.py checks).
GPU_DEPENDENCIES = ["numpy==2.5.5", "onnxruntime-gpu[cuda,cudnn]==1.32.0", "opencv-python-headless==5.1.0.95",
                    "pillow==13.0.0", "rapidocr==3.10.1", "sentencepiece==0.2.3"]
EXCLUDE_NEWER = "2026-12-23T00:00:00Z"
MIN_CUDA_VERSION = 13000  # what onnxruntime-gpu 1.32 is built for: driver 580 or newer
GPU_ENV_MARKER = "CHITRA_INDEX_GPU_RUNTIME"
GPU_MEMORY_LIMIT = 2 << 30
WEAK_PERSON = 0.50  # a person whose best match is below this has poor reference pictures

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
    "faces_missing": 18,
    "unknown_person": 19,
    "no_face_crops": 20,
    "pets_not_supported": 21,
    "usage": 64,
    "internal": 70,
    "cancelled": 130,
}


class IndexFailure(Exception):
    def __init__(self, code: str, message: str):
        super().__init__(message)
        self.code = code


class ReadFailed(Exception):
    """One photo's text or faces couldn't be read just now; the next photo's may be."""


class Cancelled(BaseException):
    """SIGINT or SIGTERM. Raised wherever the main thread is: every write is a transaction."""


# --- the models ------------------------------------------------------------------------------

@dataclass(frozen=True)
class ModelFile:
    name: str
    size: int
    sha256: str


class HubModel:
    """Files of one revision of a Hugging Face repository, kept in <data>/models."""

    name: str
    repo: str
    revision: str
    files: tuple[ModelFile, ...]

    def path(self, models: Path, file: ModelFile) -> Path:
        return models / self.name / self.revision[:12] / Path(file.name).name

    def missing_bytes(self, models: Path) -> int:
        """Files get their final name only after their checksum matched, so size is enough here."""
        return sum(f.size for f in self.files for p in [self.path(models, f)]
                   if not (p.is_file() and p.stat().st_size == f.size))

    def downloaded(self, models: Path) -> bool:
        return self.missing_bytes(models) == 0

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


class Siglip2(HubModel):
    """SigLIP 2 base, 224 px (Apache 2.0): Google's weights as exported by onnx-community.

    The fp16 weights match the full-precision model; the int8 vision tower does not (it
    loses expected photos from the top results), so don't swap it in to save space."""

    # Its scores are what the app's floor for descriptions was measured on: with another model,
    # measure again (kMinDescriptionScore in src/searchcontroller.cpp, #475), and name it in src/indexreader.cpp.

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


def open_sessions(models: dict[Path, tuple[str, tuple[int, ...]]], use_gpu: bool) -> tuple[list, str, str]:
    """onnxruntime sessions for these files (each with its input's name and shape), all on the GPU or
    all on the CPU; which of the two (cuda or cpu), and why not the GPU."""
    import numpy as np
    import onnxruntime as ort

    def start(provider: str, provider_options: dict) -> list:
        sessions = []
        for path, (name, shape) in models.items():
            options = ort.SessionOptions()
            options.log_severity_level = 3
            session = ort.InferenceSession(path, options, providers=[(provider, provider_options)])
            if session.get_providers()[0] != provider:  # onnxruntime falls back without an error
                raise RuntimeError(f"onnxruntime couldn't load {provider}")
            # A GPU that is out of memory or too old only fails once it has work.
            session.run(None, {name: np.zeros(shape, np.float32)})
            sessions.append(session)
        return sessions

    warning = ""
    if use_gpu:
        try:
            ort.preload_dlls(directory="")  # the CUDA libraries installed beside onnxruntime
            return start("CUDAExecutionProvider", {
                "gpu_mem_limit": GPU_MEMORY_LIMIT, "arena_extend_strategy": "kSameAsRequested"}), "cuda", ""
        except Exception as error:  # onnxruntime raises its own types, all plain Exceptions
            warning = f"CUDA didn't start, using the CPU: {last_line(error)}"
    return start("CPUExecutionProvider", {}), "cpu", warning


class SiglipImages:
    def __init__(self, model: Path, use_gpu: bool):
        [self.session], self.provider, self.warning = open_sessions({model: ("pixel_values", (1, 3, 224, 224))}, use_gpu)
        self.batch = 16 if self.provider == "cuda" else 8  # the fastest sizes measured; bigger ones only use more memory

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
    return [score for _, _, score in closest([[query]], vectors)]


def closest(groups: list[list[bytes]], vectors: list[bytes], least: float = -2,
            wanted: Iterable[int] | None = None) -> list[tuple[int, int, float]]:
    """For each vector that is at least this similar to one in a group: its position, the group with the
    most similar one, and how similar that is. Only where that group is one of the wanted."""
    wanted = {*range(len(groups))} if wanted is None else {*wanted}
    try:
        import numpy as np
    except ImportError:  # the test runner's Python; far too slow for a real library
        unpack = struct.Struct(f"<{len(vectors[0]) // 2}e").unpack
        own = [(g, unpack(vector)) for g, group in enumerate(groups) for vector in group]
        best = [max((sum(a * b for a, b in zip(row, vector)), -g) for g, vector in own) for row in map(unpack, vectors)]
        return [(i, -g, score) for i, (score, g) in enumerate(best) if score >= least and -g in wanted]

    def matrix(rows: list[bytes]):
        return np.frombuffer(b"".join(rows), dtype="<f2").reshape(len(rows), -1).astype(np.float32)

    scores = matrix(vectors) @ matrix([vector for group in groups for vector in group]).T
    nearest, best = scores.argmax(axis=1), scores.max(axis=1)
    owner = np.repeat(np.arange(len(groups)), [len(group) for group in groups])[nearest]
    close = np.flatnonzero((best >= least) & np.isin(owner, [*wanted]))
    return [*zip(close.tolist(), owner[close].tolist(), best[close].tolist())]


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
                # onnxruntime keeps the memory of each run for the next, but every photo and width of a line
                # asks for blocks of another size: kept, they reach the limit after a few pages of text.
                tidy = ort.RunOptions()
                tidy.add_run_config_entry("memory.enable_memory_arena_shrinkage", "gpu:0")
                for part in (self.engine._load_det_model(), self.engine._load_cls_model(), self.engine._load_rec_model()):
                    session = part.session.session
                    if session.get_providers()[0] != "CUDAExecutionProvider":
                        raise RuntimeError("onnxruntime couldn't load CUDAExecutionProvider")
                    session.run = partial(session.run, run_options=tidy)
                self.engine(np.zeros((64, 64, 3), np.uint8))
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


class YuNet(HubModel):
    """Finds faces and five points in each (MIT)."""

    name = "yunet-2023mar"
    repo = "opencv/face_detection_yunet"
    revision = "3cc26e7f1014a5ee5d74a42acee58bafc9d0a310"
    files = (ModelFile("face_detection_yunet_2023mar.onnx", 232589,
                       "8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4"),)


class SFace(HubModel):
    """Turns a face into a vector that is similar for the same person (Apache 2.0)."""

    name = "sface-2021dec"
    repo = "opencv/face_recognition_sface"
    revision = "3d7082438a6e4551e840c9b2bb60b71e8da4b524"
    files = (ModelFile("face_recognition_sface_2021dec.onnx", 38696353,
                       "0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79"),)


class Faces:
    """YuNet and SFace, from OpenCV's model zoo."""

    name = "yunet-sface-1"  # change it with anything that changes which faces are found or their vectors
    parts = (YuNet(), SFace())
    # A face at least this similar to a reference picture, and to nobody else's more, is taken for that person.
    # SFace's authors use 0.363, for pairs. With 60 people named among 13,000 press photos (LFW), one picture of
    # each, that gave each 99% of their photos and 18 of strangers; 0.42 gave 98% and 5. Requiring a distance
    # to the second-best person as well changed little up to 0.05; 0.1 gave 3.6 of strangers but lost more of their own.
    # On a real library, most faces between 0.42 and 0.46 were too small or unclear to judge.
    threshold = 0.46

    def downloaded(self, models: Path) -> bool:
        return self.missing_bytes(models) == 0

    def missing_bytes(self, models: Path) -> int:
        return sum(part.missing_bytes(models) for part in self.parts)

    def download(self, models: Path, report: Callable[[dict], None]) -> None:
        for part in self.parts:
            part.download(models, report)

    def reader(self, models: Path, use_gpu: bool) -> FaceReader:
        return FaceReader(*(part.path(models, part.files[0]) for part in self.parts), use_gpu)


Face = namedtuple("Face", "x y width height score vector")  # in pixels of the image it was found in


class FaceReader:
    side = 640  # YuNet's input
    tiled_side = 1200
    least_score = 0.7  # of YuNet; lower finds faces in foliage and clouds
    least_width = 16  # below this SFace no longer tells people apart
    # Where SFace expects the eyes, the nose and the corners of the mouth in its 112x112 input.
    points = ((38.2946, 51.6963), (73.5318, 51.5014), (56.0252, 71.7366), (41.5493, 92.3655), (70.7299, 92.2041))

    def __init__(self, detector: Path, embedder: Path, use_gpu: bool):
        import numpy as np

        [self.detector, self.embedder], self.provider, self.warning = open_sessions(
            {detector: ("input", (1, 3, self.side, self.side)), embedder: ("data", (1, 3, 112, 112))}, use_gpu)
        cells = []
        for stride in (8, 16, 32):
            rows, columns = np.mgrid[:self.side // stride, :self.side // stride]
            cells.append(np.stack([columns.ravel(), rows.ravel(), np.full(rows.size, stride)], axis=1))
        self.cells = np.concatenate(cells).astype(np.float32)

    load = staticmethod(TextReader.load)
    size = staticmethod(TextReader.size)

    def read(self, image) -> list[Face]:
        """The faces large enough to tell people apart, largest first."""
        import cv2

        try:
            return self._read(image)
        except (cv2.error, ValueError) as error:
            raise ReadFailed(str(error)) from error
        except Exception as error:
            if self.provider == "cuda":
                raise  # the CPU may manage
            raise ReadFailed(str(error)) from error

    def _read(self, image) -> list[Face]:
        import cv2
        import numpy as np

        long_side = max(image.shape[:2])
        # A thumbnail is enlarged a little, which finds more of its small faces.
        found = [self._detect(image, min(self.side / long_side, 1.5))]
        if long_side > 1.25 * self.side:  # and a large picture loses its small ones when shrunk that much
            scale = min(self.tiled_side / long_side, 1)
            small = self._detect(image, scale)
            # A larger face may be cut by the edge of a part. The first look has found it whole.
            found.append(small[small[:, 2:4].max(axis=1) * scale <= 2 * self.side - self.tiled_side])
        found = np.concatenate(found)
        kept = cv2.dnn.NMSBoxes(found[:, :4].tolist(), found[:, 14].tolist(), self.least_score, 0.3)
        faces = []
        for row in found[np.asarray(kept, dtype=int).ravel()]:
            if row[2] >= self.least_width:
                x, y, width, height = np.rint(row[:4]).astype(int).tolist()
                faces.append(Face(x, y, width, height, round(float(row[14]), 3), self._embed(image, row[4:14].reshape(5, 2))))
        return sorted(faces, key=lambda face: -face.width * face.height)

    def _detect(self, image, scale: float):
        """Rows of x, y, width, height, the five points and the score, as OpenCV's FaceDetectorYN. A picture
        larger than the input at this scale is looked at in overlapping parts."""
        import cv2
        import numpy as np

        height, width = (max(1, round(side * scale)) for side in image.shape[:2])
        if scale != 1:
            image = cv2.resize(image, (width, height), interpolation=cv2.INTER_AREA if scale < 1 else cv2.INTER_LINEAR)
        rows = []
        for top in sorted({0, max(0, height - self.side)}):
            for left in sorted({0, max(0, width - self.side)}):
                part = image[top:top + self.side, left:left + self.side]
                canvas = np.zeros((1, 3, self.side, self.side), np.float32)
                canvas[0, :, :part.shape[0], :part.shape[1]] = part.transpose(2, 0, 1)
                outputs = self.detector.run(None, {"input": canvas})
                sure, there, box, points = (np.concatenate(outputs[i:i + 3], axis=1)[0] for i in (0, 3, 6, 9))
                scores = np.sqrt(np.clip(sure[:, 0], 0, 1) * np.clip(there[:, 0], 0, 1))
                good = scores >= self.least_score
                cell, stride = self.cells[good, :2], self.cells[good, 2:]
                size = np.exp(box[good, 2:]) * stride
                corner = (cell + box[good, :2]) * stride - size / 2 + (left, top)
                points = (points[good].reshape(-1, 5, 2) + cell[:, None]) * stride[:, None] + (left, top)
                rows.append(np.concatenate([corner / scale, size / scale, points.reshape(-1, 10) / scale,
                                            scores[good, None]], axis=1))
        return np.concatenate(rows)

    def _embed(self, image, points) -> bytes:
        """The face turned, scaled and moved so that its points are where SFace expects them."""
        import cv2
        import numpy as np

        target = np.array(self.points)
        middle, target_middle = points.mean(axis=0), target.mean(axis=0)
        a, b = points - middle, target - target_middle
        turn = np.array([(a * b).sum(), (a[:, 0] * b[:, 1] - a[:, 1] * b[:, 0]).sum()]) / (a * a).sum()
        matrix = np.array([[turn[0], -turn[1]], [turn[1], turn[0]]])
        face = cv2.warpAffine(image, np.c_[matrix, target_middle - matrix @ middle], (112, 112))
        pixels = face[:, :, ::-1].transpose(2, 0, 1)[None].astype(np.float32)
        return pack(self.embedder.run(None, {"data": pixels})[0])[0]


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


GPU_PROBE = ("python", "-c", "import onnxruntime")


def uv_path() -> str | None:
    return os.environ.get("UV") or shutil.which("uv")


def gpu_env() -> dict[str, str]:
    return {k: v for k, v in os.environ.items() if k != "VIRTUAL_ENV"} | {GPU_ENV_MARKER: "1"}


def on_gpu_runtime(*command: str, offline: bool = False) -> list[str]:
    return [uv_path(), "run", *(["--offline"] if offline else []), "--isolated", "--no-project",
            "--python", f"{sys.version_info.major}.{sys.version_info.minor}", "--exclude-newer", EXCLUDE_NEWER,
            *(arg for dep in GPU_DEPENDENCIES for arg in ("--with", dep)), *command]


def gpu_runtime_downloaded() -> bool:
    """Whether GPU_DEPENDENCIES start without the network. A fraction of a second either way."""
    return bool(uv_path()) and subprocess.run(on_gpu_runtime(*GPU_PROBE, offline=True), env=gpu_env(),
                                              capture_output=True).returncode == 0


def restart_on_gpu_runtime(argv: list[str], report: Callable[[dict], None]) -> None:
    """Replace this process with the same command on GPU_DEPENDENCIES. Returns only if it can't."""
    if not uv_path():
        report({"event": "warning", "code": "gpu_runtime", "message": "uv not found, using the CPU"})
        return
    env = gpu_env()
    if not gpu_runtime_downloaded():
        report({"event": "gpu_runtime_download"})
        if subprocess.run(on_gpu_runtime(*GPU_PROBE), env=env, stdout=subprocess.DEVNULL).returncode != 0:
            report({"event": "warning", "code": "gpu_runtime",
                    "message": "The GPU runtime couldn't be installed, using the CPU"})
            return
    os.execve(uv_path(), on_gpu_runtime("python", str(Path(__file__).resolve()), *argv, offline=True), env)


# --- the catalog (read only) -----------------------------------------------------------------

class ImageFile(namedtuple("ImageFile", "rendition key path")):
    """An image to read text or faces from. rendition: medium, original or thumb. key: what the first two are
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
    video: bool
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
        SELECT a.source_id, a.asset_id, a.key, a.media_kinds, a.edited_checksum, a.composite, a.video, a.original,
               t.rel_path, c.rel_path, p.rel_path, d.rel_path, e.rel_path, o.rel_path, q.rel_path
        FROM (SELECT a.source_id, a.asset_id, a.capture_epoch_ms, a.media_kinds, a.edited_checksum,
                     a.source_id || '|' || a.asset_id AS composite,
                     COALESCE(NULLIF(m.thumb_checksum, ''), a.source_id || '|' || a.asset_id) AS key,
                     COALESCE(m.item_type, 'image') = 'video' AS video,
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

    def photo(source, asset, key, kinds, edited, composite, video, original, thumb, own_thumb, preview,
              medium, own_medium, original_file, own_original) -> Photo:
        larger = [("medium", edited, medium), ("medium", composite, own_medium)]
        if original is not None:
            larger += [("original", original and f"original:{original}", original_file),
                       ("original", f"original:{composite}", own_original)]
        return Photo(source, asset, key_hash(key), bool(kinds & SCREENSHOT), bool(video or kinds & VIDEO),
                     some(thumb, own_thumb), some(preview), tuple(ImageFile(*file) for file in larger if file[2]),
                     some(*(key for _, key, _ in larger)))

    try:
        with closing(sqlite3.connect(f"{catalog.resolve().as_uri()}?mode=ro", uri=True, timeout=30)) as db:
            return [photo(*row) for row in db.execute(sql, (SOURCE,))]
    except sqlite3.Error as error:
        raise IndexFailure("catalog_unavailable", f"Can't read {catalog}: {error}") from error


def photos_between(catalog: Path, first: int | None, last: int | None) -> set[tuple[str, str]]:
    """The visible photos taken from the first to the last of these local days (yyyymmdd; None: open-ended)."""
    where, values = "", [SOURCE]
    if first is not None:
        where, values = where + " AND local_day >= ?", [*values, first]
    if last is not None:
        where, values = where + " AND local_day > 0 AND local_day <= ?", [*values, last]  # 0: no date
    try:
        with closing(sqlite3.connect(f"{catalog.resolve().as_uri()}?mode=ro", uri=True, timeout=30)) as db:
            return {*db.execute("SELECT source_id, asset_id FROM assets "
                                f"WHERE source_id = ? AND is_deleted = 0 AND is_hidden = 0{where}", values)}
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


# name: '' for most. crops: the ids of the face crops that are cached. waiting: some aren't yet.
# pet: iCloud's pets are never matched by face, so they have no crops here.
Person = namedtuple("Person", "name crops waiting pet")
PET = 3  # their people.detection_type


def stored_people(catalog: Path) -> dict[str, Person]:
    """The people iCloud knows, merges followed as in query::Catalog::people."""
    try:
        with closing(sqlite3.connect(f"{catalog.resolve().as_uri()}?mode=ro", uri=True, timeout=30)) as db:
            db.execute("BEGIN")
            if not db.execute("SELECT 1 FROM sqlite_schema WHERE name = 'people'").fetchone():
                return {}  # a catalog that Chitra hasn't upgraded yet
            people = {person: (name, target, kind) for person, name, target, kind in db.execute(
                "SELECT person_id, CASE WHEN full_name <> '' THEN full_name ELSE display_name END, merge_target, "
                "detection_type FROM people WHERE source_id = ?", (SOURCE,))}
            crops = db.execute("SELECT person_id, crop_id, cached FROM face_crops WHERE source_id = ? "
                               "ORDER BY crop_id", (SOURCE,)).fetchall()
    except sqlite3.Error as error:
        raise IndexFailure("catalog_unavailable", f"Can't read {catalog}: {error}") from error

    def resolved(person: str) -> str:
        at, seen = person, set()
        while at in people and people[at][1] in people:
            if at in seen:
                return person  # a circle counts as no merge
            seen.add(at)
            at = people[at][1]
        return at

    owned = {person: [] for person in people if resolved(person) == person}
    waiting = set()
    for person, crop, cached in crops:
        if (owner := resolved(person)) not in owned or people[owner][2] == PET:
            continue
        if cached:
            owned[owner].append(crop)
        else:
            waiting.add(owner)
    return {person: Person(people[person][0], own, person in waiting, people[person][2] == PET)
            for person, own in owned.items()}


def crop_file(cache: Path, crop: str) -> ImageFile:
    """As face_crop_rel_path in the sidecar's db.py."""
    digest = hashlib.sha256(f"{SOURCE}|{crop}".encode()).hexdigest()
    return ImageFile("crop", crop, os.path.join(cache, "faces", digest[:2], digest[2:4], f"{digest}.jpg"))


# --- the index -------------------------------------------------------------------------------

# Text in photos (#445): what was decided for each photo, and what was read, by ocr.id.
# state: read, skipped (unlikely to hold text), failed (no readable image) or waiting (to be read).
# rendition: what it was read from: medium, original or thumb. medium_key is the ImageFile.key of the first two.
# bad_medium: the fingerprints, one a line, of those (originals too) that couldn't be decoded, so that they
# aren't tried again.
OCR_TABLE = """CREATE TABLE ocr (id INTEGER PRIMARY KEY, source_id TEXT NOT NULL, asset_id TEXT NOT NULL,
    state TEXT NOT NULL, image_key INTEGER NOT NULL, rule TEXT NOT NULL, model TEXT, rendition TEXT, medium_key TEXT,
    width INTEGER, height INTEGER, bad_medium TEXT, UNIQUE (source_id, asset_id))"""

# Faces (#446): what is known of each photo, as above, and the faces found in it, by face_photos.id. The
# box is in pixels of the image it was found in, whose size is face_photos.width and height.
# face_crops: the reference pictures of the people with a name. file: ImageFile.fingerprint. vector: NULL
# when no face was found.
FACE_TABLES = {
    "face_photos": """CREATE TABLE face_photos (id INTEGER PRIMARY KEY, source_id TEXT NOT NULL, asset_id TEXT NOT NULL,
    state TEXT NOT NULL, image_key INTEGER NOT NULL, model TEXT NOT NULL, rendition TEXT, medium_key TEXT,
    width INTEGER, height INTEGER, bad_medium TEXT, UNIQUE (source_id, asset_id))""",
    "faces": """CREATE TABLE faces (photo INTEGER NOT NULL, n INTEGER NOT NULL, x INTEGER NOT NULL, y INTEGER NOT NULL,
    width INTEGER NOT NULL, height INTEGER NOT NULL, score REAL NOT NULL, vector BLOB NOT NULL,
    PRIMARY KEY (photo, n)) WITHOUT ROWID""",
    "face_crops": """CREATE TABLE face_crops (crop_id TEXT PRIMARY KEY, file TEXT NOT NULL, model TEXT NOT NULL,
    vector BLOB) WITHOUT ROWID""",
}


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
            for table, sql in FACE_TABLES.items():
                if db.execute("SELECT sql FROM sqlite_schema WHERE name = ?", (table,)).fetchone() != (sql,):
                    for other in FACE_TABLES:
                        db.execute(f"DROP TABLE IF EXISTS {other}")
                    db.execute("DELETE FROM meta WHERE key = 'faces'")
                    for create in FACE_TABLES.values():
                        db.execute(create)
                    break
            db.executemany("INSERT OR IGNORE INTO meta VALUES (?, ?)", self.meta.items())
        return db

    def remove(self) -> None:
        for suffix in ("", "-wal", "-shm"):
            Path(f"{self.path}{suffix}").unlink(missing_ok=True)


def indexed_keys(db: sqlite3.Connection) -> dict[tuple[str, str], int]:
    return {(source, asset): key for source, asset, key in
            db.execute("SELECT source_id, asset_id, image_key FROM embeddings")}


ReadRow = namedtuple("ReadRow", "id state image_key rule model rendition medium_key bad_medium")


def ocr_rows(db: sqlite3.Connection) -> dict[tuple[str, str], ReadRow]:
    return read_rows(db, "ocr", "rule")


def face_rows(db: sqlite3.Connection) -> dict[tuple[str, str], ReadRow]:
    return read_rows(db, "face_photos", "NULL")


def read_rows(db: sqlite3.Connection, table: str, rule: str) -> dict[tuple[str, str], ReadRow]:
    return {(source, asset): ReadRow(*row) for source, asset, *row in
            db.execute(f"SELECT source_id, asset_id, id, state, image_key, {rule}, model, rendition, medium_key, bad_medium "
                       f"FROM {table}")}


def outdated(row: ReadRow, photo: Photo) -> bool:
    """The photo was edited since: what is known about its text or faces is about another picture."""
    return row.image_key != photo.image_key or bool(row.medium_key and row.medium_key not in photo.larger_keys)


def undecided(row: ReadRow | None, photo: Photo, rule: str) -> bool:
    """Whether to read it is still to be decided. iCloud's word that it is a screenshot can come later."""
    return row is None or row.rule != rule or (row.state == "skipped" and photo.screenshot)


def improvable(row: ReadRow) -> bool:
    """Read from a thumbnail only, and a medium size may do better: none was tried in vain. (An
    original may have been: that says nothing about the medium.)"""
    return row.state == "read" and row.rendition == "thumb" \
        and all(bad.startswith("original:") for bad in (row.bad_medium or "").splitlines())


def has_ocr(db: sqlite3.Connection) -> bool:
    """False for an index from before #445, or whose build hasn't got to the text yet."""
    return db.execute("SELECT 1 FROM meta WHERE key = 'ocr'").fetchone() is not None


def has_faces(db: sqlite3.Connection) -> bool:
    """False for an index from before #446, or whose build hasn't got to the faces yet."""
    return db.execute("SELECT 1 FROM meta WHERE key = 'faces'").fetchone() is not None


def fts_query(words: str) -> str | None:
    """All words must appear, each at the start of a word; "quoted words" as they stand."""
    terms = []
    for phrase, word in re.findall(r'"([^"]*)"?|([^\s"]+)', words):
        if any(c.isalnum() for c in phrase or word):
            terms.append(f'"{phrase}"' if phrase else f'"{word}"*')
    return " AND ".join(terms) or None


def ocr_matches(db: sqlite3.Connection, match: str) -> dict[tuple[str, str], dict]:
    """Every photo whose text matches, best match first, each with the text around it."""
    return {(source, asset): {"ocr": " ".join(snippet.split())} for source, asset, snippet in
            db.execute("SELECT o.source_id, o.asset_id, snippet(ocr_text, 0, '', '', '…', 16) "
                       "FROM ocr_text JOIN ocr o ON o.id = ocr_text.rowid "
                       "WHERE ocr_text MATCH ? ORDER BY ocr_text.rank, o.id", (match,))}


def face_matches(db: sqlite3.Connection, faces, people: dict[str, list[bytes]], wanted: Iterable[str],
                 least: float) -> dict[str, dict[tuple[str, str], float]]:
    """For each person wanted, given everyone's reference vectors: the photos with a face more like theirs
    than anybody else's, best first, and how alike it is."""
    names, groups = [*people], [*people.values()]
    best: dict[int, dict[int, float]] = {names.index(person): {} for person in wanted if person in people}
    rows = db.execute("SELECT photo, vector FROM faces")
    while best and (chunk := rows.fetchmany(8192)):
        for i, person, score in closest(groups, [vector for _, vector in chunk], least, best):
            photo = chunk[i][0]
            best[person][photo] = max(score, best[person].get(photo, -2))
    ids = {photo: (source, asset) for photo, source, asset in db.execute(
        "SELECT id, source_id, asset_id FROM face_photos WHERE model = ? AND id IN (SELECT value FROM json_each(?))",
        (faces.name, json.dumps([*set().union(*best.values())])))}  # another model's vectors mean nothing here
    return {names[person]: {ids[photo]: scores[photo] for photo in sorted(scores, key=lambda p: (-scores[p], p)) if photo in ids}
            for person, scores in best.items()}


def rank(db: sqlite3.Connection, query: bytes, top: int, only: Iterable[tuple[str, str]] | None = None) -> list[dict]:
    best: list[tuple[float, int, str, str]] = []
    if only is None:
        rows = db.execute("SELECT rowid, vector, source_id, asset_id FROM embeddings")
    else:  # in one statement: a word or a person can be in half the library
        rows = db.execute("SELECT e.rowid, e.vector, e.source_id, e.asset_id FROM json_each(?) j CROSS JOIN embeddings e "
                          "ON e.source_id = j.value ->> 0 AND e.asset_id = j.value ->> 1", (json.dumps([*only]),))
    while chunk := rows.fetchmany(8192):
        scores = similarities(query, [vector for _, vector, *_ in chunk])
        best += ((score, -rowid, source, asset) for score, (rowid, _, source, asset) in zip(scores, chunk))
        if len(best) > 2 * top:  # not before: the app asks for all, which are sorted once
            best = heapq.nlargest(top, best)
    return [{"source": source, "id": asset, "score": round(score, 6)} for score, _, source, asset in heapq.nlargest(top, best)]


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


def build(args: argparse.Namespace, model, ocr, faces, argv: list[str], report: Callable[[dict], None]) -> None:
    if not (args.data_dir / "catalog.db").is_file():
        raise IndexFailure("catalog_unavailable", f"No catalog in {args.data_dir}")
    if GPU_ENV_MARKER not in os.environ:  # a restart on the GPU runtime is already nice
        os.nice(10)  # the app comes first
    index, models = Index(args.data_dir / "index.db", model), args.data_dir / "models"
    with take_lock(args.data_dir), closing(index.open_for_build()) as db:
        # Before anything that can fail or take long: hidden and deleted photos leave the index, and
        # so do the text and faces of edited ones.
        photos = live_photos(args.data_dir / "catalog.db")
        known = indexed_keys(db)
        texts, seen = ocr_rows(db), face_rows(db)
        gone = (known.keys() | texts.keys() | seen.keys()) - {p.id for p in photos}

        def to_forget(rows: dict[tuple[str, str], ReadRow]) -> list[tuple[int]]:
            edited = {p.id for p in photos if (row := rows.get(p.id)) and outdated(row, p)}
            return [(row.id,) for photo_id, row in rows.items() if photo_id in gone or photo_id in edited]

        forget, forget_faces = to_forget(texts), to_forget(seen)
        with db:
            db.executemany("DELETE FROM embeddings WHERE source_id = ? AND asset_id = ?", gone)
            db.executemany("DELETE FROM ocr_text WHERE rowid = ?", forget)
            db.executemany("DELETE FROM ocr WHERE id = ?", forget)
            db.executemany("DELETE FROM faces WHERE photo = ?", forget_faces)
            db.executemany("DELETE FROM face_photos WHERE id = ?", forget_faces)

        todo, skipped = [], 0
        for photo in () if args.photo else photos:
            if known.get(photo.id) != photo.image_key:
                if path := cached_image(args.cache_dir, photo.thumbs + photo.previews):
                    todo.append((photo, path))
                else:
                    skipped += 1
        del known, texts, seen

        if not args.photo and not model.downloaded(models):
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
        done["faces"] = read_faces(db, faces, models, photos, args, may_use_gpu, report)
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
    if not args.photo:
        choose_for_text(db, model, models, photos)
    todo, rows = [], ocr_rows(db)
    for photo in photos:
        row = rows.get(photo.id)
        if row is None or row.state == "skipped":
            continue
        if chosen(args, photo) and (files := files_to_read(args.cache_dir, photo, row, unread(row, ocr))):
            todo.append((row, files))
    del rows
    todo = todo[:args.limit]

    counts, provider, started = Counter(), None, time.monotonic()
    if todo:
        session = Session(ocr.reader, may_use_gpu(), report)
        report({"event": "start", "stage": "text", "total": len(todo), "again": sum(not unread(row, ocr) for row, _ in todo),
                "provider": session.provider})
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
    rows = ocr_rows(db)
    left = text_known(rows, ocr, [photo for photo in photos if photo.id in rows], args.cache_dir)
    return {"read": counts["read"], "failed": counts["failed"],
            **{key: left[key] for key in ("skipped", *WAITING, "thumbnail_only")},
            "provider": provider, "seconds": round(time.monotonic() - started, 1)}


def chosen(args: argparse.Namespace, photo: Photo) -> bool:
    return not args.photo or photo.asset_id in args.photo


# Photos not looked at yet; those of them that need something larger than the preview they have; and,
# not among those waiting, the ones without any image.
WAITING = ("waiting", "needs_larger", "no_image")


def count_waiting(counts: Counter, cache: Path, photo: Photo, row: ReadRow | None) -> None:
    if files_to_read(cache, photo, row, True):
        counts["waiting"] += 1
    elif cached_image(cache, photo.previews):
        counts["waiting"] += 1
        counts["needs_larger"] += 1
    else:
        counts["no_image"] += 1


def unread(row: ReadRow, ocr) -> bool:
    """Chosen for its text, which hasn't been read, or by an older model."""
    return row.state == "waiting" or (row.state == "read" and row.model != ocr.name)


def text_known(rows: dict[tuple[str, str], ReadRow], ocr, photos: list[Photo], cache: Path, rule: str | None = None) -> Counter:
    """How many photos are read, skipped, failed or waiting. With a rule, those to be chosen by it wait too."""
    counts = Counter()
    for photo in photos:
        row = rows.get(photo.id)
        if rule and undecided(row, photo, rule):
            if cached_image(cache, photo.thumbs + photo.previews) or larger_images(cache, photo):
                counts["waiting"] += 1  # it may hold none, so nothing larger is needed yet
                continue
            if row is None:  # with no image to go by, a build chooses only a screenshot
                counts["no_image"] += photo.screenshot
                continue
        if outdated(row, photo) or unread(row, ocr):
            count_waiting(counts, cache, photo, row)
        else:
            counts[row.state] += 1
            if improvable(row):
                counts["thumbnail_only"] += 1
                counts["larger_here"] += bool(files_to_read(cache, photo, row, False))
    return counts


def files_to_read(cache: Path, photo: Photo, row: ReadRow | None, again: bool) -> list[ImageFile]:
    """What to try for its text or faces, best first; without `again`, only what is better than what was read."""
    bad = (row and row.bad_medium or "").split("\n")
    # Of the kind it was read from, only a file that comes before that one is better, also when that one has
    # left the cache since. An original is as good as a medium.
    better = photo.larger_keys
    if not again and row.medium_key in better:
        better = better[:better.index(row.medium_key)]
    files = [file for file in larger_images(cache, photo)
             if (again or row.rendition in (None, "thumb") or (row.rendition == file.rendition and file.key in better))
             and (fingerprint := file.fingerprint()) and fingerprint not in bad]
    if again and (path := cached_image(cache, photo.thumbs)):  # a preview is too small
        files.append(ImageFile("thumb", None, path))
    return files


def passing(error: Exception) -> bool:
    """Whether reading the same file may work another time: it isn't the file that is damaged."""
    return isinstance(error, (ReadFailed, MemoryError)) or bool(getattr(error, "errno", None))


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
            if passing(error):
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


def read_faces(db: sqlite3.Connection, faces, models: Path, photos: list[Photo], args: argparse.Namespace,
               may_use_gpu: Callable[[], bool], report: Callable[[dict], None]) -> dict:
    if not faces.downloaded(models):
        faces.download(models, report)
    rows, photos = face_rows(db), [photo for photo in photos if not photo.video]
    todo = []
    for photo in photos:
        row = rows.get(photo.id)
        if chosen(args, photo) and (files := files_to_read(args.cache_dir, photo, row, row is None or row.model != faces.name)):
            todo.append((photo, row, files))
    todo = todo[:args.limit]
    people = stored_people(args.data_dir / "catalog.db")
    crops = [crop for person in people.values() if person.name for crop in person.crops]
    known = crop_vectors(db, faces, args.cache_dir, crops)
    new = [crop for crop in crops if crop not in known and crop_file(args.cache_dir, crop).fingerprint()]
    with db:
        db.executemany("DELETE FROM face_crops WHERE crop_id = ?",
                       [row for row in db.execute("SELECT crop_id FROM face_crops").fetchall() if row[0] not in known])
        db.execute("INSERT OR IGNORE INTO meta VALUES ('faces', '1')")  # from here on, no match means no match

    counts, provider, started = Counter(), None, time.monotonic()
    if todo or new:
        # A few crops alone are quicker on the CPU than CUDA is to start.
        session = Session(partial(faces.reader, models), bool(todo) and may_use_gpu(), report)
        for crop, file, vector in embed_crops(session, args.cache_dir, new):
            with db:
                db.execute("INSERT OR REPLACE INTO face_crops VALUES (?, ?, ?, ?)", (crop, file, faces.name, vector))
    if todo:
        again = sum(row is not None and row.model == faces.name for _, row, _ in todo)
        report({"event": "start", "stage": "faces", "total": len(todo), "again": again, "provider": session.provider})
        started = time.monotonic()
        for (photo, row, _), (file, image, bad, damaged) in decoded(partial(first_readable, session.model.load), todo, 8):
            found = None
            if file:
                with suppress(ReadFailed):  # left as it is, for the next build
                    found = session.run("read", image)
            bad = "\n".join(filter(None, [row and row.bad_medium, *bad])) or None
            with db:
                if found is not None or (damaged and (row is None or row.model != faces.name)):
                    size = session.model.size(image) if found is not None else (None, None)
                    [photo_id] = db.execute(
                        "INSERT INTO face_photos (source_id, asset_id, state, image_key, model, rendition, medium_key, width, "
                        "height, bad_medium) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?) ON CONFLICT (source_id, asset_id) DO UPDATE SET "
                        "state = excluded.state, model = excluded.model, rendition = excluded.rendition, "
                        "medium_key = excluded.medium_key, width = excluded.width, height = excluded.height, "
                        "bad_medium = excluded.bad_medium RETURNING id",
                        (*photo.id, "failed" if found is None else "read", photo.image_key, faces.name,
                         file and file.rendition, file and file.key, *size, bad)).fetchone()
                    db.execute("DELETE FROM faces WHERE photo = ?", (photo_id,))
                    db.executemany("INSERT INTO faces VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
                                   [(photo_id, n, *face) for n, face in enumerate(found or ())])
                elif row and bad:
                    db.execute("UPDATE face_photos SET bad_medium = ? WHERE id = ?", (bad, row.id))
            counts["failed" if found is None else "read"] += 1
            counts["found"] += len(found or ())
            provider = session.provider
            report(progress("faces", counts["read"] + counts["failed"], len(todo), started, provider))
    left = faces_known(face_rows(db), faces, photos, args.cache_dir)
    return {"read": counts["read"], "failed": counts["failed"], "found": counts["found"],
            **{key: left[key] for key in WAITING}, "provider": provider,
            "seconds": round(time.monotonic() - started, 1)}


def current(row: ReadRow | None, faces, photo: Photo) -> bool:
    """What is known about its faces is about the photo as it is, and from this model."""
    return row is not None and row.model == faces.name and not outdated(row, photo)


def faces_known(rows: dict[tuple[str, str], ReadRow], faces, photos: list[Photo], cache: Path) -> Counter:
    """How many photos are read, failed or waiting."""
    counts = Counter()
    for photo in photos:
        if photo.video:
            continue
        row = rows.get(photo.id)
        if current(row, faces, photo):
            counts[row.state] += 1
        else:
            count_waiting(counts, cache, photo, row)
    return counts


def crop_vectors(db: sqlite3.Connection, faces, cache: Path, crops: list[str]) -> dict[str, bytes | None]:
    """Those of the crops that are in the index as they are in the cache now, or no longer in the cache."""
    known = {}
    for crop in crops:
        row = db.execute("SELECT file, vector FROM face_crops WHERE crop_id = ? AND model = ?", (crop, faces.name)).fetchone()
        if row and crop_file(cache, crop).fingerprint() in (row[0], None):
            known[crop] = row[1]
    return known


def embed_crops(session: Session, cache: Path, crops: list[str]) -> Iterator[tuple[str, str, bytes | None]]:
    """Each crop with its file's fingerprint and the vector of its largest face, None without one. Leaves out
    those that can't be read just now."""
    for crop in crops:
        file = crop_file(cache, crop)
        if not (fingerprint := file.fingerprint()):
            continue
        try:
            found = session.run("read", session.model.load(file.path))
        except Exception as error:
            if passing(error):
                continue
            found = []
        yield crop, fingerprint, found[0].vector if found else None


def status(args: argparse.Namespace, model, ocr, faces) -> dict:
    index = Index(args.data_dir / "index.db", model)
    photos = live_photos(args.data_dir / "catalog.db")
    state, known, texts, seen, found = index.state(), {}, {}, {}, {}
    if state == "ok":
        with closing(index.open()) as db:
            known = indexed_keys(db)
            if has_ocr(db):
                texts = ocr_rows(db)
            if has_faces(db):
                seen = face_rows(db)
                found = dict(db.execute("SELECT photo, COUNT(*) FROM faces GROUP BY photo"))
    stale = [p for p in photos if known.get(p.id) != p.image_key]
    pending = sum(cached_image(args.cache_dir, p.thumbs + p.previews) is not None for p in stale)
    text = text_known(texts, ocr, photos, args.cache_dir, text_rule(model))
    looked_at = faces_known(seen, faces, photos, args.cache_dir)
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
        "missing_bytes": {"model": model.missing_bytes(args.data_dir / "models"),
                          "face_model": faces.missing_bytes(args.data_dir / "models")},
        "provider": "cpu" if problem else "cuda",
        "provider_reason": problem or "NVIDIA GPU found",
        # What it can run on needs nothing more, or it is there.
        "gpu_runtime_downloaded": not problem and (not model.gpu_runtime or GPU_ENV_MARKER in os.environ
                                                   or gpu_runtime_downloaded()),
        "text": {key: text[key] for key in ("read", "skipped", "failed", *WAITING, "thumbnail_only", "larger_here")},
        "text_model": ocr.name,
        "faces": {"found": sum(found.get(row.id, 0) for p in photos if current(row := seen.get(p.id), faces, p)),
                  **{key: looked_at[key] for key in ("read", "failed", *WAITING)}},
        "face_model": faces.name,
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


def need_faces(db: sqlite3.Connection) -> None:
    if not has_faces(db):
        raise IndexFailure("faces_missing", "The faces in photos haven't been looked for yet; build the index again")


def same_name(name: str) -> str:
    return unicodedata.normalize("NFC", " ".join(name.split())).casefold()


def reference_vectors(db: sqlite3.Connection, args: argparse.Namespace, faces,
                      named: dict[str, Person]) -> dict[str, bytes | None]:
    """Of each of these people's reference pictures that could be looked at, None where no face was found.
    From the index, and for people named or pictures replaced since the last build from the cache."""
    crops = [crop for person in named.values() for crop in person.crops]
    vectors = crop_vectors(db, faces, args.cache_dir, crops)
    new = [crop for crop in crops if crop not in vectors and crop_file(args.cache_dir, crop).fingerprint()]
    if new:
        models = args.data_dir / "models"
        if not faces.downloaded(models):
            raise IndexFailure("model_missing", "The face models aren't downloaded; build the index first")
        session = Session(partial(faces.reader, models), False, lambda event: None)  # quicker than starting CUDA
        vectors |= {crop: vector for crop, _, vector in embed_crops(session, args.cache_dir, new)}
    return vectors


def photos_of_people(db: sqlite3.Connection, args: argparse.Namespace, faces, named: dict[str, Person],
                     wanted: Iterable[str], least: float) -> tuple[dict[str, dict[tuple[str, str], float]], set[str]]:
    """The photos of those wanted who have a usable reference picture, and who of all these people has none
    because no face is found in any of theirs. It takes the pictures of everyone with a name: a face belongs
    to whom it is most like."""
    need_faces(db)
    vectors = reference_vectors(db, args, faces, named)
    known = {person: [vectors[crop] for crop in who.crops if vectors.get(crop)] for person, who in named.items()}
    faceless = {person for person, who in named.items()
                if who.crops and not who.waiting and all(crop in vectors and not vectors[crop] for crop in who.crops)}
    return face_matches(db, faces, {person: own for person, own in known.items() if own}, wanted, least), faceless


def query(args: argparse.Namespace, model, faces) -> list[dict]:
    match = None
    if args.ocr is not None and (match := fts_query(args.ocr)) is None:
        raise IndexFailure("usage", "--ocr needs a word to look for")
    if args.text is None and args.like is None and match is None and args.person is None:
        raise IndexFailure("usage", "give --text, --like, --ocr or --person")
    models = args.data_dir / "models"
    with closing(open_index(args, model)) as db:
        if args.text is not None:
            if not model.downloaded(models):
                raise IndexFailure("model_missing", "The model isn't downloaded; build the index first")
            wanted = model.embed_texts(models, [args.text])[0]
        if args.person is not None:
            named = {person: who for person, who in stored_people(args.data_dir / "catalog.db").items() if who.name}
            # Per --person, everyone who goes by one of its names, or whose id it is. A name a pet shares with a person
            # means the person.
            wanted_people = []
            for names in args.person:
                asked = {*map(same_name, names)}
                called = [person for person, who in named.items() if same_name(who.name) in asked or person in names]
                if not called:
                    raise IndexFailure("unknown_person", f"iCloud Photos has no person named {' or '.join(names)}")
                wanted_people.append([person for person in called if not named[person].pet])
                if not wanted_people[-1]:
                    raise IndexFailure("pets_not_supported",
                                       f"{' or '.join(names)} is a pet, and Chitra can't find pets by their faces")
        between = None
        if args.first is not None or args.last is not None:
            between = photos_between(args.data_dir / "catalog.db", args.first, args.last)
        db.execute("BEGIN")  # one snapshot: a build may replace or remove rows meanwhile
        found: dict[tuple[str, str], dict] | None = None  # the photos that may be returned; None: any
        if args.person is not None:
            least = faces.threshold if args.min_person is None else args.min_person
            photos, faceless = photos_of_people(db, args, faces, named, {*chain(*wanted_people)}, least)
            groups, weak = [], []
            for names, people_of_name in zip(args.person, wanted_people):
                theirs = [photos[person] for person in people_of_name if person in photos]
                if not theirs:
                    who = " or ".join(names)
                    if faceless.issuperset(people_of_name):
                        raise IndexFailure("no_face_crops",
                                           f"None of iCloud's reference pictures of {who} shows a face Chitra can use")
                    raise IndexFailure("no_face_crops", f"There is no usable reference picture of {who} on this computer "
                                                        "yet: Chitra downloads those iCloud has when it syncs")
                # Of every face in the index, whatever else narrows the search. Only a least below WEAK_PERSON
                # can leave such a match.
                if max((score for own in theirs for score in own.values()), default=1) < WEAK_PERSON:
                    weak.append(" or ".join(names))
                groups.append({photo: max(own.get(photo, -2) for own in theirs) for photo in set().union(*theirs)})
            # All of them are in it: as sure as the least sure one.
            scores = {photo: min(group[photo] for group in groups) for photo in set.intersection(*map(set, groups))}
            unsure = {"person_weak": weak} if weak and args.json else {}  # on each result, for `chitra search`
            found = {photo: {"person": round(scores[photo], 6), **unsure}
                     for photo in sorted(scores, key=lambda p: (-scores[p], p))}
        if match:
            need_ocr(db)
            texts = ocr_matches(db, match)
            found = texts if found is None else {photo: more | texts[photo] for photo, more in found.items() if photo in texts}
        if between is not None:
            found = {photo: {} for photo in between} if found is None else {
                photo: more for photo, more in found.items() if photo in between}
        if args.text is None and args.like is None:
            return [{"source": source, "id": asset, **more} for (source, asset), more in found.items()][:args.top]
        if args.text is None:
            wanted = stored_vector(db, args.like)
        ranked = rank(db, wanted, args.top or 20, found)
        return ranked if found is None else [result | found[result["source"], result["id"]] for result in ranked]


def embed(args: argparse.Namespace, model) -> dict:
    """The vector of a description, as the index stores those of photos, for the app to rank them by."""
    models = args.data_dir / "models"
    if not model.downloaded(models):
        raise IndexFailure("model_missing", "The model isn't downloaded; build the index first")
    [vector] = model.embed_texts(models, [args.text])
    return {"model": model.name, "revision": model.revision, "vector": b64encode(vector).decode()}


def shared_photos(catalog: Path) -> set[tuple[str, str]]:
    """Those in the Shared Library, by CatalogFilter.library's rule."""
    try:
        with closing(sqlite3.connect(f"{catalog.resolve().as_uri()}?mode=ro", uri=True, timeout=30)) as db:
            return set(db.execute("SELECT source_id, asset_id FROM assets WHERE source_id = ? AND zone_name >= 'SharedSync' "
                                  "AND zone_name < 'SharedSynd' AND is_deleted = 0 AND is_hidden = 0", (SOURCE,)))
    except sqlite3.Error as error:
        raise IndexFailure("catalog_unavailable", f"Can't read {catalog}: {error}") from error


def people(args: argparse.Namespace, model, faces) -> dict:
    """How many photos each person with a name is in, as `query --person` finds them, and in how many of all
    photos faces have been looked for."""
    catalog = args.data_dir / "catalog.db"
    with closing(open_index(args, model)) as db:
        named = {person: who for person, who in stored_people(catalog).items() if who.name}
        shown = live_photos(catalog)
        if args.library:
            shared = shared_photos(catalog)
            shown = [photo for photo in shown if (photo.id in shared) == (args.library == "shared")]
        visible = {photo.id for photo in shown}
        db.execute("BEGIN")
        photos, _ = photos_of_people(db, args, faces, named, named, faces.threshold)
        rows, pictures = face_rows(db), [photo for photo in shown if not photo.video]
        looked = sum(current(row := rows.get(photo.id), faces, photo) and row.state in ("read", "failed") for photo in pictures)
        # null: there is nothing to go by, which isn't the same as no photos.
        return {"people": [{"id": person, "photos": len(photos[person].keys() & visible) if person in photos else None}
                           for person in named],
                "looked_at": looked, "of": len(pictures)}


def larger(args: argparse.Namespace, model, ocr, faces) -> list[dict]:
    """The photos that a file of this size would help, newest first. medium: to read their text, before all
    those whose text hasn't been read. thumb: to look for faces in, when there is only a preview."""
    photos, cache = live_photos(args.data_dir / "catalog.db"), args.cache_dir

    def only_preview(photo: Photo, row: ReadRow | None) -> bool:
        return not files_to_read(cache, photo, row, True) and cached_image(cache, photo.previews) is not None

    with closing(open_index(args, model)) as db:
        db.execute("BEGIN")
        if args.size == "thumb":
            need_faces(db)
            rows = face_rows(db)
            found = [photo for photo in photos if not photo.video and not current(row := rows.get(photo.id), faces, photo)
                     and only_preview(photo, row)]
        else:
            need_ocr(db)
            rows = ocr_rows(db)
            photos = [photo for photo in photos if (row := rows.get(photo.id)) and not outdated(row, photo)]
            found = [photo for photo in photos if unread(row := rows[photo.id], ocr) and only_preview(photo, row)]
            found += [photo for photo in photos if not unread(row := rows[photo.id], ocr) and improvable(row)]
    return [{"source": photo.source_id, "id": photo.asset_id} for photo in found]


def text(args: argparse.Namespace, model) -> list[dict]:
    """What was read in these photos."""
    columns = "o.source_id, o.asset_id, o.state, o.rendition, o.width, o.height"
    with closing(open_index(args, model)) as db:
        db.execute("BEGIN")
        need_ocr(db)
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
            "start": {"images": "Indexing", "text": "Reading the text in", "faces": "Looking for faces in"}.get(
                event.get("stage"), "") + " {total} photos on {provider}",
            "progress": "{done} of {total} ({rate} a second)",
            "done": "Indexed {indexed}, removed {removed}, unreadable {failed}, no cached image {skipped_no_image}; "
                    "read the text in {text[read]}, found {faces[found]} faces in {faces[read]}",
        }[kind].format(**event), flush=True)
    return report


def printable(value) -> str:
    """What is written in a photo must not control the terminal."""
    return "".join(c if c.isprintable() else " " for c in str(value))


def positive(value: str) -> int:
    if (number := int(value)) < 1:
        raise ValueError(value)
    return number


def local_day(value: str) -> int:
    if not re.fullmatch(r"[0-9]{4}-[0-9]{2}-[0-9]{2}", value):
        raise argparse.ArgumentTypeError(f"{value} is not a date like 2024-06-30")
    try:
        date.fromisoformat(value)
    except ValueError as error:
        raise argparse.ArgumentTypeError(f"{value}: {error}") from error
    return int(value.replace("-", ""))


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
    command.add_argument("--photo", action="append", metavar="ID",
                         help="only read the text and find the faces in this photo (can be repeated), if it has a larger "
                              "image now, and index nothing new")
    command.add_argument("--cpu", action="store_true", help="don't use the GPU")
    command.add_argument("--json-progress", dest="json", action="store_true")
    command = commands.add_parser("status", parents=[common], help="what is indexed")
    command.add_argument("--json", action="store_true")
    command = commands.add_parser("query", parents=[common], help="photos by what they show, say or who is in them")
    what = command.add_mutually_exclusive_group()
    what.add_argument("--text")
    what.add_argument("--like", metavar="[SOURCE:]ID")
    command.add_argument("--ocr", metavar="WORDS", help="only photos with these words in them")
    command.add_argument("--person", action="append", nargs="+", metavar="NAME",
                         help="only photos of the people iCloud Photos has under this name, or under any of these "
                              "(repeated: only photos that all of them are in)")
    command.add_argument("--from", dest="first", type=local_day, metavar="YYYY-MM-DD", help="only photos taken on this day or later")
    command.add_argument("--to", dest="last", type=local_day, metavar="YYYY-MM-DD", help="only photos taken on this day or earlier")
    command.add_argument("--min-person", type=float, metavar="SCORE",
                         help="how alike a face must be, besides being most like theirs (default: 0.46)")
    command.add_argument("--top", type=positive, help="default: 20, or all without --text or --like")
    command.add_argument("--json", action="store_true")
    command = commands.add_parser("embed", parents=[common], help="the vector of a description, in base64")
    command.add_argument("--text", required=True)
    command.add_argument("--json", action="store_true")
    command = commands.add_parser("text", parents=[common], help="the text read in photos")
    command.add_argument("ids", nargs="+", metavar="[SOURCE:]ID")
    command.add_argument("--json", action="store_true")
    command = commands.add_parser("larger", parents=[common], help="photos that need a larger image than is cached")
    command.add_argument("size", choices=("medium", "thumb"), help="medium: to read text; thumb: to find faces")
    command.add_argument("--json", action="store_true")
    command = commands.add_parser("people", parents=[common], help="how many photos each named person is in")
    command.add_argument("--library", choices=("personal", "shared"), help="count only the photos in this one")
    command.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)
    if args.command == "build":
        args.photo = frozenset(args.photo or ())
    return args


def main(argv: list[str], model=None, ocr=None, faces=None) -> int:
    model, ocr, faces = model or Siglip2(), ocr or PpOcr(), faces or Faces()
    as_json = "--json" in argv or "--json-progress" in argv
    os.umask(0o077)

    def cancel(*_):
        raise Cancelled

    signal.signal(signal.SIGINT, cancel)
    signal.signal(signal.SIGTERM, cancel)
    try:
        args = parse(argv)
        if args.command == "build":
            build(args, model, ocr, faces, argv, reporter(as_json))
        elif args.command == "status":
            result = status(args, model, ocr, faces)
            print(json.dumps(result) if as_json else "\n".join(f"{k}: {v}" for k, v in result.items()))
        else:
            result = text(args, model) if args.command == "text" \
                else embed(args, model) if args.command == "embed" \
                else larger(args, model, ocr, faces) if args.command == "larger" \
                else (query if args.command == "query" else people)(args, model, faces)
            rows = result["people"] if args.command == "people" else [result] if args.command == "embed" else result
            print(json.dumps(result) if as_json else "\n".join(
                "  ".join(printable(value) for value in row.values() if value is not None) for row in rows))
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
