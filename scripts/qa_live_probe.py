#!/usr/bin/env python3
"""Opt-in live iCloud session recheck (never prompts for password; emits redacted summary only)."""
import json
from pathlib import Path
import subprocess
import sys


def main() -> int:
    binary = Path(sys.argv[1])
    proc = subprocess.run([str(binary), "probe", "--recheck", "--json"], capture_output=True, text=True, timeout=90)
    if not proc.stdout.strip():
        print(proc.stderr.strip() or f"probe exited {proc.returncode} with no JSON output", file=sys.stderr)
        return proc.returncode or 1
    try:
        data = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        print(f"Failed to parse probe JSON: {exc}", file=sys.stderr)
        return 1

    # Emit strictly redacted summary — never print raw filenames, emails, or zone identifiers.
    libraries = data.get("libraries") or []
    summary = {
        "ok": bool(data.get("ok")),
        "reused_session": bool(data.get("reused_session")),
        "trusted_session": bool(data.get("trusted_session")),
        "adp_blocked": bool(data.get("adp_blocked")),
        "library_count": len(libraries),
        "libraries_with_sync_token": sum(1 for lib in libraries if lib.get("has_sync_token")),
        "libraries_thumb_ok": sum(1 for lib in libraries if lib.get("thumb_download_ok") is True),
        "error": data.get("error") or "",
    }
    print(json.dumps(summary, indent=2))
    if proc.returncode != 0 or not summary["ok"] or not summary["reused_session"] or summary["adp_blocked"]:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
