#!/usr/bin/env python3
"""Opt-in measurement of a whole synthetic sync that adds face crops, with their files and catalog.

Run from sync/: PYTHONPATH=src:tests .venv/bin/python tests/measure_face_crops.py --crops 200 --rtt-ms 200
Set CHITRA_SYNC_SRC to another checkout's sync/src to measure that one. TMPDIR says which disk.
Only the CDN below pyicloud's session is fake; no account or network is used.
"""
from __future__ import annotations

import argparse
import json
import resource
import tempfile
import threading
import time
from pathlib import Path
from urllib.parse import urlsplit
from unittest.mock import patch

import requests

from fake_cloudkit import FakeTransport, FakeZone, real_session
from scale_harness import make_server
from chitra_sync import reading
from chitra_sync.db import face_crop_rel_path


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--crops", type=int, default=200)
    parser.add_argument("--rtt-ms", type=float, default=200)
    parser.add_argument("--existing-assets", type=int, default=0,
                        help="prepare this many photos before timing the sync that adds the crops")
    parser.add_argument("--drop-every", type=int, default=0,
                        help="drop the first GET of every Nth crop, then sync until all are there")
    parser.add_argument("--throttle-at", type=int, default=0,
                        help="answer 429 from the Nth GET on for --retry-after seconds, syncing every half second")
    parser.add_argument("--retry-after", type=float, default=3)
    args = parser.parse_args()
    zone = FakeZone(count=max(1, args.existing_assets), changes_page=200)
    payloads: dict[str, bytes] = {}
    seen: dict[str, int] = {}
    active = peak = refused = 0
    throttled_until = 0.0
    lock = threading.Lock()

    def answer(request: requests.PreparedRequest) -> object:
        nonlocal active, peak, refused, throttled_until
        transport.responses.clear()  # or the fake keeps every file, and the peak memory shows it
        crop = urlsplit(request.url or "").path.split("/")[-2]
        with lock:
            seen[crop] = seen.get(crop, 0) + 1
            drop = bool(args.drop_every and int(crop[1:]) % args.drop_every == 0 and seen[crop] == 1)
            active += 1
            peak = max(peak, active)
            if args.throttle_at and not throttled_until and sum(seen.values()) >= args.throttle_at:
                throttled_until = time.monotonic() + args.retry_after
            throttle = time.monotonic() < throttled_until
            refused += throttle
        try:
            time.sleep(args.rtt_ms / 1000)
            if drop:
                return requests.ConnectionError("synthetic dropped connection")
            if throttle:
                return 429, b"", {"Retry-After": f"{args.retry_after:g}"}
            return 200, payloads[crop]
        finally:
            with lock:
                active -= 1

    with tempfile.TemporaryDirectory(prefix="chitra-face-measure-") as folder:
        root = Path(folder)
        srv, _, service = make_server(root, [zone])
        transport = FakeTransport(answer)
        session = real_session(str(root / "cdn-session"), transport)
        service.library("PrimarySync").service.session = session
        try:
            if args.existing_assets:
                with patch.object(reading, "EAGER_THUMB_PREFETCH", 0):
                    srv._run_sync("incremental")
                zone.rpc_counts.clear()
            zone.set_person("P1", "Synthetic person")
            for n in range(args.crops):
                zone.set_crop(f"C{n:06d}", "P1")
            # 32 KiB synthetic JPEG-like data, unique per crop. No real portraits.
            payloads.update({c: zone.crop_file(c).ljust(32 * 1024, b"\0")
                             for c in zone.people if c.startswith("C")})
            started = time.perf_counter()
            with patch.object(reading, "EAGER_THUMB_PREFETCH", 0):
                srv._run_sync("incremental")
            first_seconds = time.perf_counter() - started
            syncs = 1
            while syncs < 60 and not srv.db.get_zone_state("PrimarySync").people_backfilled:
                time.sleep(0.5 if args.throttle_at else 0)
                with patch.object(reading, "EAGER_THUMB_PREFETCH", 0):
                    srv._run_sync("incremental")
                syncs += 1
            seconds = time.perf_counter() - started
            with srv.db._lock:
                cached = dict(srv.db._conn.execute("SELECT crop_id, cached FROM face_crops"))
            files = {str(p.relative_to(root / "cache")): p.read_bytes()
                     for p in (root / "cache/faces").rglob("*") if p.is_file()}
            expected = {face_crop_rel_path(c): data for c, data in payloads.items()}
            state = srv.db.get_zone_state("PrimarySync")
            complete = (files == expected and set(cached) == set(payloads) and all(cached.values())
                        and state is not None and state.people_backfilled)
            result = {
                "at_once": getattr(reading, "FACE_CROP_IN_FLIGHT", 1), "crops": args.crops, "rtt_ms": args.rtt_ms,
                "existing_assets": args.existing_assets, "first_seconds": round(first_seconds, 3),
                "seconds": round(seconds, 3), "syncs": syncs,
                "get_requests": len(transport.requests), "peak_gets": peak, "refused": refused,
                "files": len(files), "cached": sum(cached.values()),
                "wrong_or_missing_files": sum(files.get(path) != data for path, data in expected.items()),
                "complete": bool(complete), "peak_rss_kib": resource.getrusage(resource.RUSAGE_SELF).ru_maxrss,
                "metadata_requests": zone.rpc_counts,
            }
            print(json.dumps(result, sort_keys=True), flush=True)
            if not complete:
                raise SystemExit(1)
        finally:
            srv.shutdown()
            session.close()


if __name__ == "__main__":
    main()
