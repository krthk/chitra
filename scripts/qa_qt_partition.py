"""Run one half of a Qt suite without changing its per-process hang guard."""
import argparse
import os
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("partition", type=int, choices=(0, 1))
    parser.add_argument("report", type=Path)
    args = parser.parse_args()
    binary = str(args.binary.resolve())
    listed = subprocess.run([binary, "-functions"], check=True, capture_output=True, text=True)
    functions = [line[:-2] for line in listed.stdout.splitlines() if line.endswith("()")]
    selected = functions[args.partition::2]
    if not selected:
        parser.error("Qt suite partition has no test functions")
    args.report.parent.mkdir(parents=True, exist_ok=True)
    # Replace this wrapper so CTest times out and signals the Qt process directly.
    os.execv(binary, [binary, *selected, "-o", "-,txt", "-o", f"{args.report},junitxml"])


if __name__ == "__main__":
    main()
