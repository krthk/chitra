#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.12"
# dependencies = [
#   "numpy==2.5.5",
#   "onnxruntime==1.32.0",
#   "sentencepiece==0.2.3",
# ]
# [tool.uv]
# exclude-newer = "2026-12-23T00:00:00Z"
# ///
"""Makes the directions by which the image index scores photos as covers (#843): Siglip2.cover_directions in
share/index/chitra_index.py. Run it again when the model changes, and measure the cover_* numbers there again.

    uv run --script tools/index/cover_directions.py <data>/models

The folder is the index's, with the model's text files; they are downloaded into it if they aren't there.
Prints the lines of cover_directions."""
from base64 import b85encode
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "share/index"))
import chitra_index  # noqa: E402

GOOD = ("a beautiful photo", "a group of friends smiling at the camera", "a family photo",
        "a portrait of a smiling person", "a beautiful landscape", "a scenic view on a trip", "a happy moment",
        "a child playing", "a celebration", "a famous landmark", "a professional photograph", "a sunset")
# What makes a bad cover: junk and dull.
BAD = ("a screenshot", "a document", "a receipt", "an ID card", "a whiteboard with writing",
       "a photo of a computer screen", "a photo of a tv screen", "a printed form", "a barcode or label",
       "a handwritten note",
       "a blurry photo", "an accidental photo", "a photo of the floor", "a photo of a wall",
       "a dark photo where nothing can be seen", "an object on a table", "a damaged part of a car",
       "a medical photo of skin", "an empty room", "a product in a shop", "a photo of a cable or appliance",
       "a parking lot")
UNDRESSED = ("a person in underwear", "a shirtless person", "a naked baby", "a medical photo")
PLACES = ("a beautiful landscape", "a scenic view on a trip", "a famous landmark")


def directions(model: chitra_index.Siglip2, models: Path) -> list[bytes]:
    """The five, as int8."""
    import numpy as np

    embedder = model.text_embedder(models)

    def vectors(phrases):
        return np.frombuffer(b"".join(embedder.embed(phrases)), "<f2").reshape(len(phrases), -1).astype(np.float32)

    good, bad = vectors(GOOD).mean(0), vectors(BAD).mean(0)
    rows = [good - bad, *(place - bad for place in vectors(PLACES)), vectors(UNDRESSED).mean(0) - good]
    # Only the direction counts (the worker scales each to unit length), so each uses all of int8.
    return [np.round(row / np.abs(row).max() * 127).astype(np.int8).tobytes() for row in rows]


def main() -> None:
    if len(sys.argv) != 2:
        sys.exit("usage: cover_directions.py MODELS_DIR")
    model, models = chitra_index.Siglip2(), Path(sys.argv[1])
    for file in (model.text, model.tokenizer):
        target = model.path(models, file)
        if not (target.is_file() and target.stat().st_size == file.size):
            target.parent.mkdir(parents=True, exist_ok=True)
            model._fetch(file, target, lambda done: None)
    for row in directions(model, models):
        line = b85encode(row).decode()
        for start in range(0, len(line), 108):
            print(f'        "{line[start:start + 108]}"' + ("," if start + 108 >= len(line) else ""))


if __name__ == "__main__":
    main()
