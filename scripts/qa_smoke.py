#!/usr/bin/env python3
"""Verify the staged executable, install layout, and a real fixture render without host side effects."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib


def _png_chunk(chunk_type: bytes, data: bytes) -> bytes:
    crc = zlib.crc32(chunk_type + data) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + chunk_type + data + struct.pack(">I", crc)


def write_solid_png(path: Path, width: int, height: int, rgb: tuple[int, int, int]) -> None:
    row = b"\x00" + bytes(rgb) * width
    raw = row * height
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + _png_chunk(b"IHDR", ihdr) + _png_chunk(b"IDAT", zlib.compress(raw)) + _png_chunk(b"IEND", b"")
    path.write_bytes(png)


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def inspect_png_pixels(data: bytes) -> tuple[int, int, int, int]:
    """Decode an 8-bit RGB/RGBA PNG using stdlib only.
    Returns (width, height, red_fixture_pixels, distinct_quantized_colors).
    """
    if len(data) < 33 or data[:8] != b"\x89PNG\r\n\x1a\n":
        raise SystemExit("Invalid PNG signature")
    pos = 8
    width = height = bit_depth = color_type = 0
    idat = bytearray()
    while pos + 8 <= len(data):
        length, ctype = struct.unpack(">I4s", data[pos:pos + 8])
        chunk = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if ctype == b"IHDR":
            width, height, bit_depth, color_type, _, _, interlace = struct.unpack(">IIBBBBB", chunk)
            if bit_depth != 8 or color_type not in (2, 6) or interlace != 0:
                raise SystemExit(f"Unsupported PNG format: depth={bit_depth} color={color_type} interlace={interlace}")
        elif ctype == b"IDAT":
            idat.extend(chunk)
        elif ctype == b"IEND":
            break
    if width <= 0 or height <= 0:
        raise SystemExit("Missing PNG IHDR dimensions")

    bpp = 3 if color_type == 2 else 4
    stride = width * bpp
    raw = zlib.decompress(bytes(idat))
    if len(raw) < height * (stride + 1):
        raise SystemExit("Truncated PNG image data")

    prev = bytearray(stride)
    red_pixels = 0
    colors: set[tuple[int, int, int]] = set()
    offset = 0
    for y in range(height):
        filt = raw[offset]
        offset += 1
        recon = bytearray(raw[offset:offset + stride])
        offset += stride
        if filt == 1:
            for i in range(bpp, stride):
                recon[i] = (recon[i] + recon[i - bpp]) & 0xFF
        elif filt == 2:
            for i in range(stride):
                recon[i] = (recon[i] + prev[i]) & 0xFF
        elif filt == 3:
            for i in range(stride):
                left = recon[i - bpp] if i >= bpp else 0
                recon[i] = (recon[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif filt == 4:
            for i in range(stride):
                left = recon[i - bpp] if i >= bpp else 0
                up = prev[i]
                up_left = prev[i - bpp] if i >= bpp else 0
                recon[i] = (recon[i] + _paeth(left, up, up_left)) & 0xFF
        elif filt != 0:
            raise SystemExit(f"Unsupported PNG filter {filt}")

        # Sample every 2nd pixel for speed (~150k samples on 960x640, <40ms in pure Python).
        if y % 2 == 0:
            for x in range(0, width, 2):
                i = x * bpp
                r, g, b = recon[i], recon[i + 1], recon[i + 2]
                if r > 150 and g < 100 and b < 110:
                    red_pixels += 1
                if len(colors) < 64:
                    colors.add((r >> 4, g >> 4, b >> 4))
        prev = recon
    return width, height, red_pixels, len(colors)


def main() -> int:
    stage, artifacts = map(Path, sys.argv[1:3])
    for name in ("bin/chitra", "share/applications/chitra.desktop",
                 "share/icons/hicolor/scalable/apps/chitra.svg",
                 "share/licenses/chitra/LICENSE", "share/licenses/chitra/THIRD_PARTY_NOTICES.md",
                 "share/licenses/chitra/LGPL-3.0-only.txt", "share/licenses/chitra/GPL-3.0-only.txt"):
        if not (stage / name).is_file():
            raise SystemExit(f"Missing staged file: {name}")

    binary = str(stage / "bin/chitra")
    for flag in ("--version", "--help"):
        subprocess.run([binary, flag], check=True, timeout=10)

    shot = artifacts / "installed-smoke.png"
    default_shot = artifacts / "installed-smoke-default.png"
    with tempfile.TemporaryDirectory(prefix="chitra-smoke-fixture-") as fixture_tmp:
        fixture_dir = Path(fixture_tmp)
        write_solid_png(fixture_dir / "smoke-red.png", 160, 120, (0xD0, 0x20, 0x40))
        base_env = {k: v for k, v in os.environ.items() if k != "CHITRA_EXPERIMENTAL_LOCAL_FOLDERS"}
        base_env.update(OMARCHY_LOOK_SIZE="960x640", OMARCHY_LOOK_DELAY_MS="1200")

        def launch(screenshot: Path, extra_env: dict[str, str]) -> subprocess.CompletedProcess:
            env = dict(base_env, OMARCHY_LOOK_SCREENSHOT=str(screenshot), **extra_env)
            proc = subprocess.run([binary, str(fixture_dir)], env=env, capture_output=True, text=True, timeout=30)
            if proc.stdout:
                print(proc.stdout, end="")
            if proc.stderr:
                print(proc.stderr, end="", file=sys.stderr)
            if proc.returncode != 0:
                raise SystemExit(f"Staged binary exited {proc.returncode}")
            for bad in ("qrc:/Main.qml:", "TypeError:", "ReferenceError:"):
                if bad in proc.stderr:
                    raise SystemExit(f"Unexpected QML error in staged smoke stderr: {bad}")
            if not screenshot.is_file():
                raise SystemExit(f"Staged smoke screenshot was not created: {screenshot.name}")
            return proc

        # Default launch (F0.7): local folders are parked, so the folder argument is refused with
        # a notice and the window opens on the (empty, offline) iCloud library instead.
        default_proc = launch(default_shot, {})
        if "local folders are an experimental feature" not in default_proc.stderr:
            raise SystemExit("Default launch with a folder argument did not print the local-folders notice")
        # The fixture render opts in to local folders, the only offline way to feed it real pixels.
        launch(shot, {"CHITRA_EXPERIMENTAL_LOCAL_FOLDERS": "1"})

    is_offscreen = "offscreen" in os.environ.get("QT_QPA_PLATFORM", "").lower()
    width, height, red_pixels, distinct_colors = inspect_png_pixels(default_shot.read_bytes())
    if width < 320 or height < 240 or distinct_colors < 3:
        raise SystemExit(f"Default smoke render blank or too small: {width}x{height}, distinct_colors={distinct_colors}")
    if red_pixels >= 200:
        raise SystemExit(f"Default launch showed the local fixture (red_fixture_pixels={red_pixels}); "
                         "local folders should be off by default")

    width, height, red_pixels, distinct_colors = inspect_png_pixels(shot.read_bytes())
    if is_offscreen and (width, height) != (960, 640):
        raise SystemExit(f"Unexpected offscreen smoke render size: {width}x{height} (expected 960x640)")
    if width < 320 or height < 240:
        raise SystemExit(f"Smoke render too small: {width}x{height}")
    if red_pixels < 200 or distinct_colors < 3:
        raise SystemExit(
            f"Smoke render failed content check: red_fixture_pixels={red_pixels}, "
            f"distinct_colors={distinct_colors} ({width}x{height})"
        )
    print(
        f"Staged executable, install layout, default launch refusing the folder (local folders off), "
        f"{width}x{height} PNG, and rendered fixture tile with local folders on "
        f"(red_pixels={red_pixels}, distinct_colors={distinct_colors}) verified; visual review remains separate."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
