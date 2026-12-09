#!/usr/bin/env python3
"""Apply the existing narrow Qt lint exception without masking tool failures."""
import subprocess
import sys

process = subprocess.run([sys.argv[1], "--unqualified", "disable", *sys.argv[2:]],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
print(process.stdout, end="")
diagnostics = [line for line in process.stdout.splitlines() if line.startswith(("Warning:", "Error:"))]
unexpected = [line for line in diagnostics
              if not (line.startswith("Warning:") and
                      'Member "layoutDirection" not found on type "QQmlApplication"' in line)]
# qmllint uses 255 for diagnostic failures. Signals and other tool failures
# must not be mistaken for the one tolerated metadata warning.
raise SystemExit(1 if unexpected or process.returncode not in (0, 255) or
                 (process.returncode and not diagnostics) else 0)
