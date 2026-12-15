#!/usr/bin/env python3
"""Check tracked publication data, or locked PyPI dependencies against OSV.

Standard library only. Reports file paths and advisory IDs, never secret values.
Run Gitleaks separately for general secrets and full Git history.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import tomllib
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
SESSION_KEYS = {"session_token", "trust_token", "pcs_token", "dsid", "scnt",
                "x-apple-webauth-token"}
CC0_LICENSES = {"CC0-1.0", "PDM-1.0"}
CC0_MEDIA_EXTS = {".jpg", ".jpeg", ".png", ".heic", ".mp4", ".mov", ".webm"}


def jpeg_forbidden_markers(data: bytes) -> list[str]:
    """Return any metadata marker names (APP1/EXIF/XMP, APP13/IPTC, COM) present in a JPEG."""
    if len(data) < 4 or data[:2] != b"\xff\xd8":
        return ["not-a-jpeg"]
    found = []
    pos = 2
    size = len(data)
    while pos + 2 <= size:
        if data[pos] != 0xFF:
            break
        while pos < size and data[pos] == 0xFF:
            pos += 1
        if pos >= size:
            break
        marker = data[pos]
        pos += 1
        if marker in (0xD9, 0xDA):  # EOI or SOS (scan data)
            break
        if marker == 0x01 or 0xD0 <= marker <= 0xD7:
            continue
        if pos + 2 > size:
            break
        seg_len = struct.unpack(">H", data[pos:pos + 2])[0]
        if seg_len < 2 or pos + seg_len > size:
            break
        if marker == 0xE1:
            found.append("APP1/EXIF-or-XMP")
        elif marker == 0xED:
            found.append("APP13/IPTC")
        elif marker == 0xFE:
            found.append("COM")
        pos += seg_len
    return found


def check_cc0_fixtures(root: Path, tracked: list[str]) -> list[str]:
    """Verify tracked CC0 fixture media are declared, CC0/PD licensed, hash-matched, and EXIF-stripped."""
    cc0_dir = root / "fixtures/cc0"
    manifest_path = cc0_dir / "manifest.json"
    tracked_cc0 = [name for name in tracked if name.startswith("fixtures/cc0/")]
    if not tracked_cc0:
        return []
    if not manifest_path.is_file():
        return ["fixtures/cc0/manifest.json: missing manifest for tracked CC0 fixtures"]
    try:
        manifest = json.loads(manifest_path.read_text())
    except (OSError, json.JSONDecodeError) as exc:
        return [f"fixtures/cc0/manifest.json: invalid JSON ({exc})"]

    failures = []
    declared: dict[str, str] = {}
    assets = manifest.get("assets")
    if not isinstance(assets, list) or not assets:
        return ["fixtures/cc0/manifest.json: assets list is missing or empty"]
    for idx, entry in enumerate(assets):
        if not isinstance(entry, dict):
            failures.append(f"fixtures/cc0/manifest.json: asset[{idx}] is not an object")
            continue
        lic = entry.get("license")
        src = str(entry.get("source_url", ""))
        if lic not in CC0_LICENSES:
            failures.append(f"fixtures/cc0/manifest.json: {entry.get('id', idx)} has non-CC0 license {lic!r}")
        if not src.startswith("https://"):
            failures.append(f"fixtures/cc0/manifest.json: {entry.get('id', idx)} missing https source_url")
        for key, sha_key in (("file", "sha256"), ("video_file", "video_sha256")):
            fname = entry.get(key)
            if not fname:
                continue
            rel = f"fixtures/cc0/{fname}"
            if "/" in fname or "\\" in fname or fname in (".", ".."):
                failures.append(f"fixtures/cc0/manifest.json: invalid filename {fname!r}")
                continue
            declared[rel] = str(entry.get(sha_key, ""))

    tracked_media = {name for name in tracked_cc0 if Path(name).suffix.lower() in CC0_MEDIA_EXTS}
    for extra in sorted(tracked_media - set(declared)):
        failures.append(f"{extra}: untracked by fixtures/cc0/manifest.json")
    for rel, expected_sha in sorted(declared.items()):
        path = root / rel
        if not path.is_file():
            failures.append(f"{rel}: declared in manifest.json but missing")
            continue
        data = path.read_bytes()
        actual_sha = hashlib.sha256(data).hexdigest()
        if not re.fullmatch(r"[0-9a-f]{64}", expected_sha):
            failures.append(f"{rel}: missing or invalid sha256 in manifest.json")
        elif actual_sha != expected_sha:
            failures.append(f"{rel}: sha256 mismatch with manifest.json")
        if path.suffix.lower() in (".jpg", ".jpeg"):
            markers = jpeg_forbidden_markers(data)
            if markers:
                failures.append(f"{rel}: unstripped JPEG metadata ({', '.join(markers)})")
    return failures


def account_json(value):
    if isinstance(value, dict):
        return any(str(k).lower() in SESSION_KEYS or account_json(v) for k, v in value.items())
    if isinstance(value, list):
        return any(account_json(v) for v in value)
    return False


def check_files(root):
    raw = subprocess.check_output(["git", "ls-files", "-z"], cwd=root)
    tracked = [name for name in raw.decode().split("\0") if name]
    failures = []
    for name in tracked:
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
    failures.extend(check_cc0_fixtures(root, tracked))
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
