#!/usr/bin/env python3
"""Check tracked publication data, or locked PyPI dependencies against OSV.

Standard library only. Reports file paths and advisory IDs, never secret values.
Run Gitleaks separately for general secrets and full Git history.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import tomllib
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
SESSION_KEYS = {"session_token", "trust_token", "pcs_token", "dsid", "scnt",
                "x-apple-webauth-token"}


def account_json(value):
    if isinstance(value, dict):
        return any(str(k).lower() in SESSION_KEYS or account_json(v) for k, v in value.items())
    if isinstance(value, list):
        return any(account_json(v) for v in value)
    return False


def check_files(root):
    raw = subprocess.check_output(["git", "ls-files", "-z"], cwd=root)
    failures = []
    for name in raw.decode().split("\0"):
        if not name:
            continue
        path = Path(name)
        base = path.name
        if ("icloud-session" in path.parts or ".worktrees" in path.parts
                or base in {"catalog.db", "catalog.db-wal", "catalog.db-shm", "apple-id"}
                or base == ".env" or (base.startswith(".env.") and base != ".env.example")
                or path.suffix in {".session", ".cookies", ".cookiejar", ".p12", ".pfx", ".pem", ".key"}):
            failures.append(f"{name}: account data or private configuration path")
            continue
        source = root / path
        if source.is_symlink() and not source.resolve().is_relative_to(root.resolve()):
            failures.append(f"{name}: symlink points outside the source tree")
            continue
        if not source.is_file():
            continue  # a staged deletion
        data = source.read_bytes()
        if data.startswith((b"SQLite format 3\0", b"# Netscape HTTP Cookie File", b"#LWP-Cookies-")):
            failures.append(f"{name}: database or cookie-jar contents")
        if b"\0" in data:
            continue
        text = data.decode(errors="replace")
        if re.search(r"/(?:home|Users)/[A-Za-z0-9_.-]+/", text):
            failures.append(f"{name}: personal home-directory path")
        if path.suffix == ".json":
            try:
                if account_json(json.loads(text)):
                    failures.append(f"{name}: account/session JSON fields")
            except json.JSONDecodeError:
                pass  # schema/content validation belongs to the consuming tool
    return failures


def query_osv(queries):
    request = urllib.request.Request("https://api.osv.dev/v1/querybatch",
                                     json.dumps({"queries": queries}).encode(),
                                     {"Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=30) as response:
        return json.load(response)


def check_dependencies(lock, query=query_osv):
    packages = [p for p in tomllib.loads(lock.read_text())["package"] if "registry" in p["source"]]
    queries = [{"package": {"name": p["name"], "ecosystem": "PyPI"}, "version": p["version"]}
               for p in packages]
    response = query(queries)
    results = response["results"]
    if not isinstance(results, list) or len(results) != len(packages):
        raise ValueError("OSV returned incomplete dependency results")
    failures = []
    for package, result in zip(packages, results):
        if not isinstance(result, dict) or not isinstance(result.get("vulns", []), list):
            raise ValueError("OSV returned malformed dependency results")
        for vuln in result.get("vulns", []):
            failures.append(f"{package['name']} {package['version']}: {vuln['id']}")
    return len(packages), failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("check", choices=("files", "dependencies"))
    args = parser.parse_args()
    try:
        if args.check == "files":
            failures = check_files(ROOT)
            print("Tracked publication-data check")
        else:
            count, failures = check_dependencies(ROOT / "sync/uv.lock")
            print(f"OSV checked {count} locked PyPI dependencies")
        for failure in failures:
            print(f"FAIL: {failure}")
        return 1 if failures else 0
    except (OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError):
        print("FAIL: publication check could not complete; inspect configuration or service availability",
              file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
