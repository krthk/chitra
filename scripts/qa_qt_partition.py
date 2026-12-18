"""Run one part of a Qt suite without changing its per-process hang guard."""
import argparse
import os
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("partition", type=int, help="0-based")
    parser.add_argument("partitions", type=int)
    parser.add_argument("report", type=Path)
    parser.add_argument("--except", dest="excluded", nargs="+", default=[], metavar="FUNCTION",
                        help="functions another CTest entry runs")
    args = parser.parse_args()
    if not 0 <= args.partition < args.partitions:
        parser.error("partition must be between 0 and partitions - 1")
    binary = str(args.binary.resolve())
    listed = subprocess.run([binary, "-functions"], check=True, capture_output=True, text=True)
    functions = [line[:-2] for line in listed.stdout.splitlines() if line.endswith("()")]
    unknown = sorted(set(args.excluded) - set(functions))
    if unknown:
        parser.error(f"--except names no such test function: {', '.join(unknown)}")
    functions = [name for name in functions if name not in args.excluded]
    selected = functions[args.partition::args.partitions]
    if not selected:
        parser.error("Qt suite partition has no test functions")
    args.report.parent.mkdir(parents=True, exist_ok=True)
    # Replace this wrapper so CTest times out and signals the Qt process directly.
    os.execv(binary, [binary, *selected, "-o", "-,txt", "-o", f"{args.report},junitxml"])


if __name__ == "__main__":
    main()
