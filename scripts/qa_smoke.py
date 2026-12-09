#!/usr/bin/env python3
"""Verify the staged executable and an isolated render, without installing on the host."""
import os
from pathlib import Path
import struct
import subprocess
import sys

stage, artifacts = map(Path, sys.argv[1:])
for name in ("bin/chitra", "share/applications/chitra.desktop", "share/icons/hicolor/scalable/apps/chitra.svg",
             "share/licenses/chitra/LICENSE"):
    if not (stage / name).is_file():
        raise SystemExit(f"Missing staged file: {name}")
binary = str(stage / "bin/chitra")
for flag in ("--version", "--help"):
    subprocess.run([binary, flag], check=True, timeout=10)
shot = artifacts / "installed-smoke.png"
env = dict(os.environ, OMARCHY_LOOK_SCREENSHOT=str(shot), OMARCHY_LOOK_SIZE="960x640", OMARCHY_LOOK_DELAY_MS="600")
subprocess.run([binary], env=env, check=True, timeout=30)
png = shot.read_bytes()
if png[:8] != b"\x89PNG\r\n\x1a\n" or struct.unpack(">II", png[16:24]) != (960, 640):
    raise SystemExit("Missing or incorrect smoke render")
print("Staged executable, install layout and 960x640 PNG verified; visual review remains separate.")
