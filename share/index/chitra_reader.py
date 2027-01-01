"""The reader (#994): given a question and a photo, how likely it is that the photo answers it, p(yes).

The model is Qwen3-VL-Reranker-2B (Apache 2.0). Only chitra_index.py imports this, and only for what needs the
reader, so that no other command pays for it. It runs on READER_DEPENDENCIES there. It has three parts:

- `make` writes the model as one ONNX file from its published weights, with `onnx` and numpy. No PyTorch, no exporter:
  the model is two stacks of ordinary layers, and what depends on a picture's size is worked out before it runs.
- `Inputs` makes what that file takes of a question and some pictures.
- `Session` runs it on the GPU.
"""
from __future__ import annotations

from collections.abc import Callable
from contextlib import redirect_stdout
import json
import math
from pathlib import Path
import struct
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageOps

GRAPH, DATA = "reader.onnx", "reader.onnx.data"  # the second has the weights, and the first names it

# --- writing the file ------------------------------------------------------------------------
# A change to anything here changes the file, and with it every p a little: measure again before shipping one, and
# put its new checksums into Reader.made_files in chitra_index.py. Everyone then downloads the weights again.

ORT = "com.microsoft"  # onnxruntime's own operators
VISION_LAYERS, TEXT_LAYERS = 24, 28
WIDTH, VISION, HEADS, KV_HEADS, HEAD = 2048, 1024, 16, 8, 128
IMAGE_TOKEN = 151655
# Here the model makes its very large values: with this one matrix in 8 bits, every p rises by 0.03. In 16 it costs 13 MB.
SENSITIVE = "model.language_model.layers.2.mlp.down_proj"
TABLE_ROWS = 8192  # of the table of words, turned to 8 bits at a time: the whole table takes 1.2 GB in 32


class Weights:
    """The tensors of a safetensors file, all of them bfloat16, as float32."""

    def __init__(self, path: Path):
        self.path = path
        with open(path, "rb") as file:
            size, = struct.unpack("<Q", file.read(8))
            self.header, self.start = json.loads(file.read(size)), 8 + size

    def shape(self, name: str) -> list[int]:
        return self.header[name]["shape"]

    def __call__(self, name: str, first: int = 0, rows: int | None = None) -> np.ndarray:
        shape = self.shape(name)
        if self.header[name]["dtype"] != "BF16":
            raise ValueError(f"{name} is not bfloat16")
        row = math.prod(shape[1:])
        rows = shape[0] - first if rows is None else min(rows, shape[0] - first)
        raw = np.fromfile(self.path, "<u2", rows * row, offset=self.start + self.header[name]["data_offsets"][0] + 2 * first * row)
        return (raw.astype(np.uint32) << 16).view(np.float32).reshape(rows, *shape[1:])


class Graph:
    """Nodes by short calls. Weights go to the data file as they come, in 16 bits unless said otherwise."""

    def __init__(self, data):
        self.data, self.nodes, self.weights, self.names = data, [], [], set()

    def op(self, kind: str, *inputs: str, outputs: int = 1, domain: str = "", name: str = "", **attributes):
        from onnx import helper

        name = f"{name or kind}_{len(self.nodes) + 1}"
        out = [name + (f"_{k}" if k else "") for k in range(outputs)]
        self.nodes.append(helper.make_node(kind, list(inputs), out, name=name, domain=domain, **attributes))
        return out[0] if outputs == 1 else out

    def tensor(self, name: str, dtype, shape: tuple[int, ...]):
        from onnx import TensorProto, helper

        self.weights.append(TensorProto(name=name, data_type=helper.np_dtype_to_tensor_dtype(np.dtype(dtype)), dims=shape))
        self.names.add(name)
        return self.weights[-1]

    def begin(self, name: str, dtype, shape: tuple[int, ...]) -> str:
        """A weight in the data file, whose bytes the caller writes next."""
        from onnx import TensorProto

        tensor = self.tensor(name, dtype, shape)
        self.data.write(b"\0" * (-self.data.tell() % 4096))
        tensor.data_location = TensorProto.EXTERNAL
        for key, value in (("location", DATA), ("offset", self.data.tell()), ("length", math.prod(shape) * np.dtype(dtype).itemsize)):
            tensor.external_data.add(key=key, value=str(value))
        return name

    def weight(self, name: str, value: np.ndarray, real=np.float16) -> str:
        value = np.ascontiguousarray(value.astype(real) if value.dtype == np.float32 else value)
        if value.nbytes < 1024:
            self.tensor(name, value.dtype, value.shape).raw_data = value.tobytes()
        else:
            self.begin(name, value.dtype, value.shape)
            self.data.write(value.tobytes())
        return name

    def shape(self, *dims: int) -> str:
        name = "shape_" + "_".join(map(str, dims)).replace("-", "m")
        return name if name in self.names else self.weight(name, np.array(dims, np.int64))

    def product(self, x: str, name: str, value: np.ndarray, whole: bool) -> str:
        """x times a matrix (inputs, outputs): in 16 bits if `whole`, else in 8, with a scale for each 32 of them."""
        if whole:
            return self.op("MatMul", x, self.weight(name, value), name=name)
        blocks = value.T.reshape(value.shape[1], -1, 32)  # every matrix here has a multiple of 32 inputs
        furthest = np.take_along_axis(blocks, np.abs(blocks).argmax(-1, keepdims=True), -1)
        scale = furthest / -128  # the largest value of a block is exact, as in onnxruntime's own quantizer
        steps = np.rint(np.divide(blocks, scale, out=np.zeros_like(blocks), where=scale != 0))
        return self.op("MatMulNBits", x, self.weight(f"{name}_q8", np.clip(steps + 128, 0, 255).astype(np.uint8)),
                       self.weight(name + "_scale", scale[..., 0]), domain=ORT, name=name,
                       K=value.shape[0], N=value.shape[1], bits=8, block_size=32)

    def half(self, x: str) -> str:
        from onnx import TensorProto

        return self.op("Cast", x, to=TensorProto.FLOAT16)

    def full(self, x: str) -> str:
        from onnx import TensorProto

        return self.op("Cast", x, to=TensorProto.FLOAT)


def make(weights: Path, tokenizer: Path, folder: Path, step: Callable[[int], None]) -> None:
    """Writes GRAPH and DATA into `folder`, the same to the last bit each time. `step` hears how many layers are done.

    The layers are those of the published model, with onnxruntime's own attention, and nothing the reader has no use
    for: no cache, and no vocabulary at the end. There the last token's row meets one vector, the row of "yes" less that
    of "no". Normalisation runs in 32 bits, as its squares overflow 16 on some runtimes. Attention has no mask, so the
    pictures of a batch are of one size and the question is the same."""
    from onnx import TensorProto, helper, save
    from tokenizers import Tokenizer

    read, words = Weights(weights), Tokenizer.from_file(str(tokenizer))
    with open(folder / DATA, "wb") as data:
        g = Graph(data)

        def linear(x: str, name: str, bias: bool = True) -> str:
            x = g.product(x, name + ".weight", read(name + ".weight").T, whole=name == SENSITIVE)
            return g.op("Add", x, g.weight(name + ".bias", read(name + ".bias"))) if bias else x

        def normal(kind: str, x: str, name: str, *parts: str) -> str:
            return g.half(g.op(kind, g.full(x), *(g.weight(f"{name}.{part}", read(f"{name}.{part}"), np.float32) for part in parts),
                               axis=-1, epsilon=1e-6, stash_type=1, name=name))

        def norm(x: str, name: str) -> str:
            return normal("LayerNormalization", x, name, "weight", "bias")

        def rms(x: str, name: str) -> str:
            return normal("SimplifiedLayerNormalization", x, name, "weight")

        def turned(x: str, cos: str, sin: str) -> str:
            """Rotary positions, on (batch, tokens, heads, size)."""
            a, b = g.op("Split", x, outputs=2, axis=-1, num_outputs=2)
            return g.op("Concat", g.op("Sub", g.op("Mul", a, cos), g.op("Mul", b, sin)),
                        g.op("Add", g.op("Mul", b, cos), g.op("Mul", a, sin)), axis=-1)

        def angles(x: str) -> tuple[str, str]:
            x = g.op("Unsqueeze", x, g.shape(2))
            return g.half(g.op("Cos", x)), g.half(g.op("Sin", x))

        # The picture.
        v = "model.visual."
        x = g.op("MatMul", g.half("patches"), g.weight("patch", read(v + "patch_embed.proj.weight").reshape(VISION, -1).T))
        x = g.op("Add", x, g.weight("patch.bias", read(v + "patch_embed.proj.bias")))
        place = g.op("Gather", g.weight("places", read(v + "pos_embed.weight")), "place_index", axis=0)
        place = g.op("Mul", place, g.op("Unsqueeze", g.half("place_weight"), g.shape(-1)))
        x = g.op("Add", x, g.op("ReduceSum", place, g.shape(2), keepdims=0))
        cos, sin = angles("patch_angles")
        nothing = g.weight("no_picture", np.zeros((1, WIDTH), np.float32))

        def merged(x: str, name: str, after: bool) -> str:
            """Four patches become one token: (the tokens of every picture and an empty one, width)."""
            four = g.shape(-1, VISION * 4)
            x = norm(g.op("Reshape", x, four), name + ".norm") if after else g.op("Reshape", norm(x, name + ".norm"), four)
            x = linear(g.op("Gelu", linear(x, name + ".linear_fc1")), name + ".linear_fc2")
            return g.op("Concat", x, nothing, axis=0)

        deep = []
        for k in range(VISION_LAYERS):
            b = f"{v}blocks.{k}."
            qkv = g.op("Reshape", linear(norm(x, b + "norm1"), b + "attn.qkv"), g.shape(0, 0, 3 * HEADS, 64))
            q, key, value = g.op("Split", qkv, outputs=3, axis=2, num_outputs=3)
            flat = g.shape(0, 0, VISION)
            q, key, value = (g.op("Reshape", t, flat) for t in (turned(q, cos, sin), turned(key, cos, sin), value))
            y = g.op("MultiHeadAttention", q, key, value, domain=ORT, num_heads=HEADS, name=b + "attn")
            x = g.op("Add", x, linear(y, b + "attn.proj"))
            y = g.op("Gelu", linear(norm(x, b + "norm2"), b + "mlp.linear_fc1"), approximate="tanh")
            x = g.op("Add", x, linear(y, b + "mlp.linear_fc2"))
            if k in (5, 11, 17):
                deep.append(merged(x, f"{v}deepstack_merger_list.{len(deep)}", True))
            step(k + 1)
        image = merged(x, v + "merger", False)

        # The text, with the picture's tokens in their places.
        t = "model.language_model."
        table, scales = t + "embed_tokens.weight", []
        g.begin("words", np.int8, tuple(read.shape(table)))  # a scale for each word
        for first in range(0, read.shape(table)[0], TABLE_ROWS):
            rows = read(table, first, TABLE_ROWS)
            scales.append(np.abs(rows).max(1, keepdims=True) / 127)
            data.write(np.rint(rows / np.maximum(scales[-1], 1e-9)).astype(np.int8).tobytes())
        x = g.op("Gather", "words", "ids", axis=0, name="words")
        x = g.op("Mul", g.half(x), g.op("Gather", g.weight("words_scale", np.concatenate(scales)), "ids", axis=0))
        is_image = g.op("Equal", "ids", g.weight("image_token", np.array(IMAGE_TOKEN, np.int64)))
        is_word = g.half(g.op("Unsqueeze", g.op("Not", is_image), g.shape(-1)))
        x = g.op("Add", g.op("Mul", x, is_word), g.op("Gather", image, "image_index", axis=0))
        cos, sin = angles("text_angles")
        total = g.op("Cast", g.op("Squeeze", g.op("Shape", "ids", start=1, end=2), g.shape(0)), to=TensorProto.INT32)
        for k in range(TEXT_LAYERS):
            b = f"{t}layers.{k}."
            y = rms(x, b + "input_layernorm")
            q, key, value = (linear(y, f"{b}self_attn.{n}_proj", False) for n in "qkv")
            q = turned(rms(g.op("Reshape", q, g.shape(0, 0, HEADS, HEAD)), b + "self_attn.q_norm"), cos, sin)
            key = turned(rms(g.op("Reshape", key, g.shape(0, 0, KV_HEADS, HEAD)), b + "self_attn.k_norm"), cos, sin)
            q, key = g.op("Reshape", q, g.shape(0, 0, HEADS * HEAD)), g.op("Reshape", key, g.shape(0, 0, KV_HEADS * HEAD))
            y = g.op("GroupQueryAttention", q, key, value, "", "", "last", total, outputs=3, domain=ORT, num_heads=HEADS,
                     kv_num_heads=KV_HEADS, name=b + "self_attn")[0]
            x = g.op("Add", x, linear(y, b + "self_attn.o_proj", False))
            y = rms(x, b + "post_attention_layernorm")
            gate, up = linear(y, b + "mlp.gate_proj", False), linear(y, b + "mlp.up_proj", False)
            y = g.op("Mul", g.op("Mul", gate, g.op("Sigmoid", gate)), up)
            x = g.op("Add", x, linear(y, b + "mlp.down_proj", False))
            if k < len(deep):
                x = g.op("Add", x, g.op("Gather", deep[k], "image_index", axis=0))
            step(VISION_LAYERS + k + 1)
        x = g.op("GatherND", x, g.op("Cast", "last", to=TensorProto.INT64), batch_dims=1)
        x = g.full(rms(x, t + "norm"))
        yes, no = (read(table, words.token_to_id(word), 1)[0] for word in ("yes", "no"))
        g.weights.append(helper.make_tensor("yes_less_no", TensorProto.FLOAT, (WIDTH, 1), (yes - no).tolist()))
        g.nodes.append(helper.make_node("MatMul", [x, "yes_less_no"], ["logit"]))
        g.nodes.append(helper.make_node("Sigmoid", ["logit"], ["yes"]))

    real, whole, short = TensorProto.FLOAT, TensorProto.INT64, TensorProto.INT32
    takes = {"patches": (real, "patch", 1536), "place_index": (whole, "patch", 4), "place_weight": (real, "patch", 4),
             "patch_angles": (real, "patch", 32), "ids": (whole, "token"), "text_angles": (real, "token", 64),
             "image_index": (whole, "token"), "last": (short, 1)}
    graph = helper.make_graph(
        g.nodes, "reader", [helper.make_tensor_value_info(name, kind, ["batch", *shape]) for name, (kind, *shape) in takes.items()],
        [helper.make_tensor_value_info(name, real, ["batch", 1]) for name in ("yes", "logit")], g.weights)
    # Not checked with onnx.checker: it doesn't know SimplifiedLayerNormalization, which is onnxruntime's own.
    save(helper.make_model(graph, opset_imports=[helper.make_opsetid("", 21), helper.make_opsetid(ORT, 1)], ir_version=10),
         folder / GRAPH)


# --- what goes in ----------------------------------------------------------------------------
# The prompt, the size of a picture, its patches and the positions are those of the published model's own script.

PROMPT = ('<|im_start|>system\nJudge whether the Document meets the requirements based on the Query and the Instruct provided. '
          'Note that the answer can only be "yes" or "no".<|im_end|>\n<|im_start|>user\n'
          "<Instruct>: Retrieve images or text relevant to the user's query.<Query>:{question}\n"
          "<Document>:<|vision_start|>{picture}<|vision_end|><|im_end|>\n<|im_start|>assistant\n")
QUESTION_TOKENS = 256  # some 200 words; of a longer question, the start. Memory goes by tokens (Session.batch_tokens)
TOKENS = 400  # of a picture, at most: all there is to see in a thumbnail
FACTOR = 32  # pixels of a side that become one token: patches of 16, merged two by two
SIDE = 48  # the model's own table of positions is 48 by 48


def size(width: int, height: int) -> tuple[int, int]:
    """(width, height) a picture gets: whole tokens, at most TOKENS of them."""
    w, h = (max(FACTOR, round(n / FACTOR) * FACTOR) for n in (width, height))
    if w * h > TOKENS * FACTOR**2:
        by = math.sqrt(width * height / (TOKENS * FACTOR**2))
        # A very narrow one keeps a token of width, and is as long as the others allow.
        w, h = (min(TOKENS, max(1, math.floor(n / by / FACTOR))) * FACTOR for n in (width, height))
    elif w * h < 4 * FACTOR**2:
        by = math.sqrt(4 * FACTOR**2 / (width * height))
        w, h = (math.ceil(n * by / FACTOR) * FACTOR for n in (width, height))
    return w, h


def patches(picture: Image.Image) -> np.ndarray:
    """(patches, 1536), in the model's order: the four of a token together."""
    a = np.asarray(picture, dtype=np.float32).transpose(2, 0, 1) / 127.5 - 1
    h, w = a.shape[1] // 16, a.shape[2] // 16
    a = a.reshape(3, h // 2, 2, 16, w // 2, 2, 16).transpose(1, 4, 2, 5, 0, 3, 6)  # rows, columns, 2, 2, colour, 16, 16
    a = np.repeat(a[:, :, :, :, :, None], 2, axis=5)  # to the model, a still is a film of two equal frames
    return a.reshape(h * w, 1536)


def patch_places(h: int, w: int) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """For each patch: the four entries of the position table around it, their weights, and its rotary angles."""
    def along(n: int) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
        at = np.linspace(0, SIDE - 1, n, dtype=np.float32)
        low = at.astype(np.int64)
        return low, np.minimum(low + 1, SIDE - 1), at - low

    def ordered(grid: np.ndarray) -> np.ndarray:
        return grid.reshape(h // 2, 2, w // 2, 2, -1).transpose(0, 2, 1, 3, 4).reshape(h * w, -1)

    (r0, r1, dr), (c0, c1, dc) = along(h), along(w)
    index = np.stack([np.add.outer(r * SIDE, c) for r in (r0, r1) for c in (c0, c1)], -1)
    weight = np.stack([np.multiply.outer(r, c) for r in (1 - dr, dr) for c in (1 - dc, dc)], -1)
    inverse = 1.0 / 10000.0 ** (np.arange(0, 32, 2, dtype=np.float32) / 32)
    rows, columns = np.meshgrid(np.arange(h), np.arange(w), indexing="ij")
    angles = np.concatenate([rows[..., None] * inverse, columns[..., None] * inverse], -1)
    return ordered(index), ordered(weight).astype(np.float32), ordered(angles).astype(np.float32)


def text_angles(start: int, rows: int, columns: int, length: int) -> np.ndarray:
    """(tokens, 64) rotary angles of `length` tokens, a picture of rows by columns beginning at `start`: of the time, the
    row and the column, interleaved."""
    r, c = np.meshgrid(np.arange(rows), np.arange(columns), indexing="ij")
    picture = np.stack([np.zeros(rows * columns, np.int64), r.ravel(), c.ravel()]) + start
    after = np.arange(length - start - rows * columns) + picture.max() + 1
    place = np.concatenate([np.tile(np.arange(start), (3, 1)), picture, np.tile(after, (3, 1))], 1)
    inverse = 1.0 / 5000000.0 ** (np.arange(0, 128, 2, dtype=np.float32) / 128)
    which = np.zeros(64, np.int64)
    which[1:60:3], which[2:60:3] = 1, 2
    return (place[which].T * inverse).astype(np.float32)


class Inputs:
    def __init__(self, tokenizer: Path):
        from tokenizers import Tokenizer

        self.tokenizer = Tokenizer.from_file(str(tokenizer))

    def ids(self, question: str, size: tuple[int, int]) -> list[int]:
        """The tokens of the question with a picture of this size."""
        question = question.replace("<|", "< |")  # its words are never the prompt's own marks
        words = self.tokenizer.encode(question, add_special_tokens=False)
        if len(words.ids) > QUESTION_TOKENS:
            question = question[:words.offsets[QUESTION_TOKENS - 1][1]]
        picture = "<|image_pad|>" * (size[0] * size[1] // FACTOR**2)
        return self.tokenizer.encode(PROMPT.format(question=question, picture=picture), add_special_tokens=False).ids

    def __call__(self, ids: list[int], pictures: list[Image.Image]) -> dict[str, np.ndarray]:
        """What the file takes of these tokens and pictures of one size."""
        n, (w, h) = len(pictures), (side // 16 for side in pictures[0].size)
        tokens, start = h * w // 4, ids.index(IMAGE_TOKEN)
        # Where each token finds its picture's row among those of all; the one after the last is empty.
        image_index = np.full((n, len(ids)), n * tokens, np.int64)
        image_index[:, start:start + tokens] = np.arange(n * tokens).reshape(n, tokens)
        place_index, place_weight, patch_angles = patch_places(h, w)
        same = {"place_index": place_index, "place_weight": place_weight, "patch_angles": patch_angles,
                "ids": np.array(ids, np.int64), "text_angles": text_angles(start, h // 2, w // 2, len(ids)),
                "last": np.array([len(ids) - 1], np.int32)}
        return {"patches": np.stack([patches(picture) for picture in pictures]), "image_index": image_index,
                **{name: np.repeat(value[None], n, axis=0) for name, value in same.items()}}


# --- running it ------------------------------------------------------------------------------

def load(path: str) -> Image.Image:
    """A picture as the reader takes it."""
    with Image.open(path) as image:
        image = ImageOps.exif_transpose(image).convert("RGB")
    return image.resize(size(*image.size))


def drawn() -> Image.Image:
    """The picture of the self-check, a red disc on white. No font and no file, so it is the same everywhere."""
    picture = Image.new("RGB", (480, 352), "white")
    ImageDraw.Draw(picture).ellipse((140, 76, 340, 276), fill=(220, 20, 30))
    return picture


class Session:
    """On the GPU or not at all: on a processor a photo takes seconds."""

    batch = 8  # pictures at a time; more are no faster
    # And tokens, of pictures and words together, which is what takes memory: 2,400 fit in 3 GB. Thumbnails, of about 165
    # each, still go eight at a time, and the largest pictures four.
    batch_tokens = 2000

    def __init__(self, folder: Path, tokenizer: Path, memory: int):
        import onnxruntime as ort

        self.inputs = Inputs(tokenizer)
        with redirect_stdout(sys.stderr):  # where it says what it can't load; standard output is for the answers
            ort.preload_dlls(directory="")  # the CUDA libraries installed beside onnxruntime
        options = ort.SessionOptions()
        options.log_severity_level = 3
        options.add_session_config_entry("session.intra_op.allow_spinning", "0")
        # By default onnxruntime turns to the processor by itself when CUDA fails, now or in a later run, and says so on
        # standard output, among the answers.
        self.session = ort.InferenceSession(folder / GRAPH, options, enable_fallback=0, providers=[
            ("CUDAExecutionProvider", {"gpu_mem_limit": memory, "arena_extend_strategy": "kSameAsRequested"})])
        if self.session.get_providers()[0] != "CUDAExecutionProvider":
            raise RuntimeError("onnxruntime couldn't load CUDAExecutionProvider")
        # Each size of picture asks for blocks of another size. Kept for the next run, they would reach the limit. Given
        # back, what stays on the GPU between two questions is the weights, 2.3 GB, and a run takes no longer.
        self.tidy = ort.RunOptions()
        self.tidy.add_run_config_entry("memory.enable_memory_arena_shrinkage", "gpu:0")

    load = staticmethod(load)
    drawn = staticmethod(drawn)

    def read(self, question: str, pictures: list[Image.Image]) -> list[float]:
        """p(yes) for each picture, in order."""
        sizes: dict[tuple[int, int], list[int]] = {}
        for at, picture in enumerate(pictures):
            sizes.setdefault(picture.size, []).append(at)
        found = [0.0] * len(pictures)
        for shape, places in sizes.items():
            ids = self.inputs.ids(question, shape)
            batch = max(1, min(self.batch, self.batch_tokens // len(ids)))
            for first in range(0, len(places), batch):
                some = places[first:first + batch]
                [yes] = self.session.run(["yes"], self.inputs(ids, [pictures[at] for at in some]), self.tidy)
                if not np.isfinite(yes).all():
                    raise RuntimeError("the GPU gave something that isn't a number")
                for at, p in zip(some, yes[:, 0].tolist()):
                    found[at] = p
        return found
