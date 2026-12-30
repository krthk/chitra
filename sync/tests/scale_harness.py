"""Sidecar scale harness (F0.8b): chitra-sync against a deterministic fake CloudKit.

Opt-in and heavy by default (300k assets). Run from the repository root:

    bin/sync-scale                          # every scenario at 300k
    bin/sync-scale --assets 60000 --scenarios crawl,delta
    bin/sync-scale --json build/sync-scale.json

Scenarios:
  crawl       initial newest-first crawl: wall time, peak RSS, write-lock hold
              times seen by a separate "UI" process, WAL size, catalog_batch count
  resume      crawl SIGKILLed at random points in separate processes, with remote
              churn between runs, then completed: no lost or extra assets
  delta       one changes/zone delta of --delta changes after a long absence
  massdelete  --mass-delete permanent removals held by one sync, then applied by the user
  backfill    background thumbnail queue vs. on-screen (priority=high) requests:
              viewport latency, backfill order, cancellation under load

Nothing here uses the network or real credentials. The normal test suite runs
a small-scale version of the same checks (test_sync_scale.py).
"""

from __future__ import annotations

import argparse
import contextlib
import io
import json
import multiprocessing as mp
import os
import random
import signal
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from typing import Any
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
# CHITRA_SYNC_SRC points the harness at another copy of the sidecar package (for
# example one exported from master with `git archive`) for before/after numbers.
sys.path.insert(0, os.environ.get("CHITRA_SYNC_SRC") or str(HERE.parent / "src"))

from fake_cloudkit import FakeService, FakeZone, build_zone_at_epoch  # noqa: E402

from chitra_sync import downloader as downloader_mod  # noqa: E402
from chitra_sync import reading as reading_mod  # noqa: E402
from chitra_sync import records as records_mod  # noqa: E402
from chitra_sync import server as server_mod  # noqa: E402
from chitra_sync.server import SyncServer  # noqa: E402


# --------------------------------------------------------------------------
# Process metrics
# --------------------------------------------------------------------------
def load_avg() -> list[float]:
    return [round(x, 2) for x in os.getloadavg()]


def _status_kb(field: str) -> int:
    try:
        with open("/proc/self/status", encoding="ascii") as fh:
            for line in fh:
                if line.startswith(field + ":"):
                    return int(line.split()[1])
    except OSError:
        pass
    return 0


def rss_mb() -> float:
    return round(_status_kb("VmRSS") / 1024.0, 1)


def reset_peak_rss() -> None:
    """Linux: writing 5 to clear_refs resets VmHWM to the current RSS."""
    try:
        with open("/proc/self/clear_refs", "w", encoding="ascii") as fh:
            fh.write("5")
    except OSError:
        pass


def peak_rss_mb() -> float:
    return round(_status_kb("VmHWM") / 1024.0, 1)


# --------------------------------------------------------------------------
# Event sink (the UI's stdout reader)
# --------------------------------------------------------------------------
class EventSink(io.TextIOBase):
    """Collects sidecar JSONL events with arrival times; thread-safe via SyncServer._out_lock."""

    def __init__(self, keep_ready: bool = True) -> None:
        super().__init__()
        self._buf = ""
        self.counts: dict[str, int] = {}
        self.batches: list[dict[str, Any]] = []
        self.ready: list[tuple[float, str, str]] = []
        self.failed: list[dict[str, Any]] = []
        self.progress: list[dict[str, Any]] = []
        self.order: list[tuple[str, dict[str, Any]]] = []  # catalog, progress, auth and error events in arrival order
        self.activity: list[tuple[str, dict[str, Any]]] = []  # sync_progress and background_progress
        self.keep_ready = keep_ready
        self.cond = threading.Condition()

    def writable(self) -> bool:
        return True

    def write(self, s: str) -> int:
        self._buf += s
        while "\n" in self._buf:
            line, self._buf = self._buf.split("\n", 1)
            if line.strip():
                self._on_event(json.loads(line))
        return len(s)

    def _on_event(self, ev: dict[str, Any]) -> None:
        name = str(ev.get("event"))
        with self.cond:
            self.counts[name] = self.counts.get(name, 0) + 1
            if name in ("catalog_batch", "sync_progress", "auth_state", "error"):
                self.order.append((name, ev))
            if name in ("sync_progress", "background_progress"):
                self.activity.append((name, ev))
            if name == "catalog_batch":
                self.batches.append(ev)
            elif name == "asset_ready" and self.keep_ready:
                self.ready.append((time.monotonic(), ev["asset_id"], ev["tier"]))
            elif name == "asset_failed":
                self.failed.append(ev)
            elif name == "sync_progress":
                self.progress.append(ev)
            self.cond.notify_all()

    def wait_ready(self, ids: set[str], timeout: float) -> float | None:
        deadline = time.monotonic() + timeout
        with self.cond:
            while True:
                got = {aid for _, aid, _ in self.ready}
                if ids <= got:
                    return max(t for t, aid, _ in self.ready if aid in ids)
                left = deadline - time.monotonic()
                if left <= 0:
                    return None
                self.cond.wait(left)


# --------------------------------------------------------------------------
# A separate "UI" process that keeps reading and briefly writing the catalog
# --------------------------------------------------------------------------
def _ui_probe(db_path: str, stop: Any, out: Any, interval: float) -> None:
    conn = sqlite3.connect(db_path, timeout=30.0, isolation_level=None)
    conn.execute("PRAGMA busy_timeout = 30000")
    waits: list[float] = []
    reads: list[float] = []
    wal_max = 0
    wal = db_path + "-wal"
    while not stop.is_set():
        t0 = time.perf_counter()
        conn.execute("BEGIN IMMEDIATE")  # like CatalogDb::recordCacheEntry/touch
        t1 = time.perf_counter()
        conn.execute("COMMIT")
        waits.append((t1 - t0) * 1000.0)
        t2 = time.perf_counter()
        conn.execute(
            "SELECT asset_id FROM assets WHERE is_deleted = 0 AND is_hidden = 0 "
            "ORDER BY capture_epoch_ms DESC LIMIT 200"
        ).fetchall()
        reads.append((time.perf_counter() - t2) * 1000.0)
        try:
            wal_max = max(wal_max, os.path.getsize(wal))
        except OSError:
            pass
        time.sleep(interval)
    conn.close()
    out.put({"waits": waits, "reads": reads, "wal_max": wal_max})


def _pct(values: list[float], p: float) -> float:
    if not values:
        return 0.0
    vs = sorted(values)
    return round(vs[min(len(vs) - 1, int(p / 100.0 * len(vs)))], 2)


class UiProbe:
    def __init__(self, db_path: Path, interval: float = 0.01) -> None:
        ctx = mp.get_context("spawn")
        self._stop = ctx.Event()
        self._q = ctx.Queue()
        self._p = ctx.Process(target=_ui_probe, args=(str(db_path), self._stop, self._q, interval), daemon=True)

    def __enter__(self) -> "UiProbe":
        self._p.start()
        time.sleep(0.3)
        return self

    def __exit__(self, *exc: Any) -> None:
        self._stop.set()
        res = self._q.get(timeout=60)
        self._p.join(10)
        self.result = {
            "ui_write_wait_ms": {
                "n": len(res["waits"]), "p50": _pct(res["waits"], 50), "p99": _pct(res["waits"], 99),
                "max": round(max(res["waits"], default=0.0), 2),
            },
            "ui_read_ms": {"p50": _pct(res["reads"], 50), "p99": _pct(res["reads"], 99),
                           "max": round(max(res["reads"], default=0.0), 2)},
            "wal_max_mb": round(res["wal_max"] / 1048576.0, 1),
        }


# --------------------------------------------------------------------------
# Sidecar setup
# --------------------------------------------------------------------------
def make_server(tmp: Path, zones: list[FakeZone], sink: EventSink | None = None) -> tuple[SyncServer, EventSink, FakeService]:
    service = FakeService(zones)
    sink = sink or EventSink()
    srv = SyncServer(
        db_path=tmp / "catalog.db",
        cache_dir=tmp / "cache",
        session_dir=tmp / "session",
        out_stream=sink,
        err_stream=io.StringIO(),
        service_factory=lambda *a, **kw: service,
        load_apple_id_fn=lambda: "scale@example.com",
        save_apple_id_fn=lambda _: True,
    )
    srv._do_auth_resume("scale@example.com")
    return srv, sink, service


class CatalogCase(unittest.TestCase):
    """A test with a catalog of its own."""

    PREFETCH = 0  # thumbnails a sync queues by itself

    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.tmp = Path(folder.name)
        self.db = self.tmp / "catalog.db"

    def sync_once(self, zone: FakeZone, sink: EventSink | None = None, logs: list[str] | None = None) -> EventSink:
        """One sync of a sidecar that starts and ends with it."""
        srv, sink, _ = make_server(self.tmp, [zone], sink)
        if logs is not None:
            srv._log = logs.append  # type: ignore[method-assign]
        try:
            with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", self.PREFETCH):
                srv._run_sync("incremental")
        finally:
            srv.shutdown()
        return sink

    def sql(self, sql: str, *args: Any) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.tmp / "catalog.db")) as conn, conn:
            return conn.execute(sql, args).fetchall()


class LiveSyncCase(CatalogCase):
    """A sidecar that stays between the syncs of ``self.zone``."""

    REQUESTS = ""  # the zone's list of the requests ``sync`` returns

    def setUp(self) -> None:
        if getattr(self, "srv", None) is not None:  # a subtest starting over
            self.srv.shutdown()
        super().setUp()
        self.zone = FakeZone(count=20, changes_page=3)
        self.zones = [self.zone]
        self.srv: Any = None
        self.addCleanup(lambda: self.srv and self.srv.shutdown())

    def restart(self) -> None:
        if self.srv is not None:
            self.srv.shutdown()
        self.srv, self.sink, _ = make_server(self.tmp, self.zones)

    def sync(self, on_rpc: Any = None) -> list[str | None]:
        """One sync_start on the sync thread, until it ends. The tokens of its REQUESTS."""
        if self.srv is None:
            self.restart()
        requests = getattr(self.zone, self.REQUESTS)
        asked = len(requests)
        self.zone.fault_hook = (lambda kind, _offset: on_rpc(kind)) if on_rpc else None
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            self.srv.handle_command({"cmd": "sync_start", "mode": "incremental"})
            self.srv._sync_thread.join(timeout=30)  # a guard against a hang
        self.assertFalse(self.srv._sync_thread.is_alive())
        self.zone.fault_hook = None
        return requests[asked:]

    @staticmethod
    def at(kind: str, count: int, action: Any) -> Any:
        """An on_rpc that runs ``action`` at the ``count``-th request of a kind."""
        seen = []

        def on_rpc(rpc: str) -> None:
            if rpc == kind:
                seen.append(rpc)
                if len(seen) == count:
                    action()
        return on_rpc

    @staticmethod  # not named fail(): assertEqual calls that
    def raising(exc: Exception) -> Any:
        def action() -> None:
            raise exc
        return action


def db_active_names(db_path: Path, zone: str = "PrimarySync") -> set[str]:
    conn = sqlite3.connect(str(db_path))
    try:
        rows = conn.execute(
            "SELECT asset_id FROM assets WHERE zone_name = ? AND is_deleted = 0 AND is_hidden = 0", (zone,)
        ).fetchall()
    finally:
        conn.close()
    return {r[0] for r in rows}


def catalog_mb(db_path: Path) -> float:
    with contextlib.closing(sqlite3.connect(str(db_path))) as conn:
        pages, size = (conn.execute(f"PRAGMA {name}").fetchone()[0] for name in ("page_count", "page_size"))
    return round(pages * size / 1048576.0, 1)


def txn_stats(srv: SyncServer) -> dict[str, Any]:
    stats = getattr(srv.db, "txn_stats", None)
    return stats() if callable(stats) else {}


def _phase(label: str, srv: SyncServer, db_path: Path, fn: Any) -> dict[str, Any]:
    reset = getattr(srv.db, "reset_txn_stats", None)
    if callable(reset):
        reset()
    load_before = load_avg()
    rss_before = rss_mb()
    reset_peak_rss()
    with UiProbe(db_path) as probe:
        t0 = time.perf_counter()
        fn()
        wall = time.perf_counter() - t0
    out = {
        "phase": label,
        "wall_s": round(wall, 2),
        "rss_before_mb": rss_before,
        "peak_rss_mb": peak_rss_mb(),
        "load_before": load_before,
        "load_after": load_avg(),
        "sidecar_txn": txn_stats(srv),
    }
    out.update(probe.result)
    return out


# --------------------------------------------------------------------------
# Scenarios
# --------------------------------------------------------------------------
def scenario_crawl(args: argparse.Namespace, tmp: Path) -> dict[str, Any]:
    zone = FakeZone("SharedSync-Scale" if args.shared else "PrimarySync", count=args.assets)
    if args.shared:
        zone.set_share({f"_{n:032x}": (f"Member {n}", None) for n in range(2)}, me=f"_{0:032x}")
        zone.contributors = {k: [f"_{k % 2:032x}"] for k in range(args.assets)}
    srv, sink, _ = make_server(tmp, [zone])
    try:
        res = _phase("crawl", srv, tmp / "catalog.db", lambda: srv._run_sync("incremental"))
        names = db_active_names(tmp / "catalog.db", zone.name)
        live = zone.live_names()
        res.update({
            "assets": args.assets,
            "catalog_batch_events": sink.counts.get("catalog_batch", 0),
            "sync_progress_events": sink.counts.get("sync_progress", 0),
            "rpc": dict(zone.rpc_counts),
            "missing": len(live - names),
            "extra": len(names - live),
            "assets_per_s": round(args.assets / max(res["wall_s"], 1e-9)),
            "catalog_mb": catalog_mb(tmp / "catalog.db"),
        })
        return res
    finally:
        srv.shutdown()


def _crawl_child(db: str, assets: int, epoch: int, seed: int, churn_pct: float = 1.0, rpc_ms: float = 0.0) -> int:
    tmp = Path(db).parent
    zone = build_zone_at_epoch(assets, epoch, seed=seed, churn_pct=churn_pct, rpc_latency=rpc_ms / 1000.0)
    srv, _, _ = make_server(tmp, [zone])
    try:
        srv._run_sync("incremental")
    finally:
        srv.shutdown()
    return 0


def scenario_resume(args: argparse.Namespace, tmp: Path) -> dict[str, Any]:
    """SIGKILL the crawl in child processes, churn the remote between runs, then finish."""
    rng = random.Random(args.seed)
    db = tmp / "catalog.db"
    kills: list[dict[str, Any]] = []
    t_all = time.perf_counter()
    for epoch in range(args.kills):
        delay = rng.uniform(0.5, args.kill_window)
        proc = subprocess.Popen(
            [sys.executable, __file__, "--child-crawl", str(db), "--assets", str(args.assets),
             "--epoch", str(epoch), "--seed", str(args.seed), "--churn", str(args.churn),
             "--child-rpc-ms", str(args.child_rpc_ms), *(["--record"] if args.record else [])],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        time.sleep(delay)
        finished = proc.poll() is not None
        if not finished:
            proc.send_signal(signal.SIGKILL)
        proc.wait()
        conn = sqlite3.connect(str(db))
        try:
            row = conn.execute(
                "SELECT crawl_offset, initial_crawl_done FROM sync_zones WHERE zone_name='PrimarySync'"
            ).fetchone()
            rows = conn.execute("SELECT COUNT(*) FROM assets").fetchone()[0]
        except sqlite3.Error:
            row, rows = None, 0
        finally:
            conn.close()
        kills.append({"epoch": epoch, "killed_after_s": round(delay, 2), "finished_before_kill": finished,
                      "rows": rows, "crawl_offset": row[0] if row else None, "done": row[1] if row else None})
    final_epoch = args.kills
    # Finish the crawl, then one more incremental sync replays changes since the pre-crawl token.
    for _ in range(2):
        rc = subprocess.call(
            [sys.executable, __file__, "--child-crawl", str(db), "--assets", str(args.assets),
             "--epoch", str(final_epoch), "--seed", str(args.seed), "--churn", str(args.churn),
             *(["--record"] if args.record else [])],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        if rc != 0:
            return {"phase": "resume", "error": f"child exited {rc}", "kills": kills}
    zone = build_zone_at_epoch(args.assets, final_epoch, seed=args.seed, churn_pct=args.churn)
    live = zone.live_names()
    names = db_active_names(db)
    return {
        "phase": "resume",
        "assets": args.assets,
        "kills": kills,
        "churn_pct": args.churn,
        "remote_live": len(live),
        "local_active": len(names),
        "missing": len(live - names),
        "extra": len(names - live),
        "wall_s": round(time.perf_counter() - t_all, 2),
        "load_after": load_avg(),
    }


def _crawled_server(args: argparse.Namespace, tmp: Path) -> tuple[SyncServer, EventSink, FakeZone]:
    zone = FakeZone(count=args.assets)
    srv, sink, _ = make_server(tmp, [zone])
    srv._run_sync("incremental")
    return srv, sink, zone


def scenario_delta(args: argparse.Namespace, tmp: Path) -> dict[str, Any]:
    srv, sink, zone = _crawled_server(args, tmp)
    try:
        rng = random.Random(args.seed)
        n = args.delta
        # A long absence: new photos, favourites, edits, expunged and Recently Deleted items.
        zone.add_new(n * 4 // 10)
        zone.set_favorite(zone.random_live_keys(rng, n * 2 // 10))
        zone.edit(zone.random_live_keys(rng, n // 10))
        zone.remove_permanently(zone.random_live_keys(rng, n // 10))
        zone.soft_delete(zone.random_live_keys(rng, n * 2 // 10))
        changes = len(zone.changes)
        sink.batches.clear()
        sink.counts.clear()
        rpc_before = dict(zone.rpc_counts)
        res = _phase("delta", srv, tmp / "catalog.db", lambda: srv._run_sync("incremental"))
        live = zone.live_names()
        names = db_active_names(tmp / "catalog.db")
        res.update({
            "assets": args.assets,
            "change_records": changes,
            "catalog_batch_events": sink.counts.get("catalog_batch", 0),
            "rpc": {k: zone.rpc_counts[k] - rpc_before.get(k, 0) for k in zone.rpc_counts},
            "missing": len(live - names),
            "extra": len(names - live),
        })
        return res
    finally:
        srv.shutdown()


def scenario_massdelete(args: argparse.Namespace, tmp: Path) -> dict[str, Any]:
    srv, sink, zone = _crawled_server(args, tmp)
    try:
        rng = random.Random(args.seed + 1)
        victims = zone.random_live_keys(rng, args.mass_delete)
        zone.remove_permanently(victims, typed_masters=args.typed_masters)
        sink.batches.clear()
        sink.counts.clear()
        def hold_then_apply() -> None:
            srv._run_sync("incremental")  # the mass-delete guard holds them all
            srv._write_apply_deletions(srv.db.held_deletions()[1])

        res = _phase("massdelete", srv, tmp / "catalog.db", hold_then_apply)
        conn = sqlite3.connect(str(tmp / "catalog.db"))
        total_rows, deleted_rows = conn.execute("SELECT COUNT(*), SUM(is_deleted) FROM assets").fetchone()
        conn.close()
        live = zone.live_names()
        names = db_active_names(tmp / "catalog.db")
        res.update({
            "assets": args.assets,
            "removed_remote": len(victims),
            "typed_masters": args.typed_masters,
            "tombstone_records": len(zone.changes),
            "rows_kept": total_rows,
            "rows_marked_deleted": deleted_rows,
            "catalog_batch_events": sink.counts.get("catalog_batch", 0),
            "reported_deleted": sum(int(b.get("deleted", 0)) for b in sink.batches),
            "missing": len(live - names),
            "extra": len(names - live),
        })
        return res
    finally:
        srv.shutdown()


def _order_score(ids: list[str]) -> float:
    """Fraction of consecutive pairs completed newest-first (asset names sort by age)."""
    if len(ids) < 2:
        return 1.0
    good = sum(1 for a, b in zip(ids, ids[1:]) if a > b)
    return round(good / (len(ids) - 1), 3)


def scenario_backfill(args: argparse.Namespace, tmp: Path) -> dict[str, Any]:
    srv, sink, zone = _crawled_server(args, tmp)
    try:
        # Simulated CDN: every thumbnail and lookup takes a few ms.
        zone.download_latency = args.download_ms / 1000.0
        zone.rpc_latency = args.rpc_ms / 1000.0
        # Wait for the crawl's eager newest-first prefetch to drain.
        _wait_idle(srv, 30)
        sink.ready.clear()
        rng = random.Random(args.seed)
        live = list(zone.live)
        older = live[1000:]
        backlog_keys = rng.sample(older, min(args.backlog, len(older)))
        backlog = [zone.asset_name(k) for k in backlog_keys]
        rpc0 = dict(zone.rpc_counts)
        dl0 = len(zone.downloads)
        load0 = load_avg()
        reset_peak_rss()

        # 1. A big background backlog (cacheBuffer / scrubbing), shuffled, normal priority.
        t_start = time.monotonic()
        for i in range(0, len(backlog), 200):
            srv.handle_command({"cmd": "fetch_assets", "tier": "thumb", "priority": "normal",
                                "asset_ids": backlog[i : i + 200]})
        time.sleep(0.2)
        # 2. The user lands on a screen: 24 on-screen thumbnails, some already queued in the backlog.
        viewport = [zone.asset_name(k) for k in rng.sample(older, 16) if zone.asset_name(k) not in backlog][:16]
        viewport += backlog[-8:]
        t_vp = time.monotonic()
        srv.handle_command({"cmd": "fetch_assets", "tier": "thumb", "priority": "high", "asset_ids": viewport})
        t_vp_done = sink.wait_ready(set(viewport), 120)
        vp_latency = None if t_vp_done is None else round((t_vp_done - t_vp) * 1000.0, 1)
        done_before_vp = sum(1 for t, aid, _ in sink.ready if t <= (t_vp_done or 0) and aid not in viewport)

        # 3. Fast scroll: the UI cancels most of the backlog.
        keep = set(backlog[: len(backlog) // 20])
        srv.handle_command({"cmd": "cancel_fetches", "tier": "thumb",
                            "asset_ids": [a for a in backlog if a not in keep]})
        t_cancel = time.monotonic()
        _wait_idle(srv, 300)
        drain_s = round(time.monotonic() - t_cancel, 2)
        bg_order = [aid for _, aid, _ in sink.ready if aid in keep]
        state = _queue_state(srv)
        return {
            "phase": "backfill",
            "assets": args.assets,
            "backlog": len(backlog),
            "download_ms": args.download_ms,
            "rpc_ms": args.rpc_ms,
            "viewport_latency_ms": vp_latency,
            "backlog_done_before_viewport": done_before_vp,
            "kept_after_cancel": len(keep),
            "downloads": len(zone.downloads) - dl0,
            "drain_after_cancel_s": drain_s,
            "lookup_rpcs": zone.rpc_counts["lookup"] - rpc0.get("lookup", 0),
            "kept_ready": len(bg_order),
            "kept_order_newest_first": _order_score(bg_order),
            "queue_state_after": state,
            "failed": len(sink.failed),
            "total_s": round(time.monotonic() - t_start, 2),
            "peak_rss_mb": peak_rss_mb(),
            "load_before": load0,
            "load_after": load_avg(),
        }
    finally:
        srv.shutdown()


def _queue_len(srv: SyncServer) -> int:
    return len(srv._downloader._dl_heap)


def _queue_state(srv: SyncServer) -> dict[str, int]:
    out: dict[str, int] = {"dl_queue": _queue_len(srv)}
    for name in ("_resolving_assets", "_batch_resolved_miss", "_live_assets", "_awaiting"):
        out[name] = len(getattr(srv, name))
    out["_fetch_state"] = len(srv._downloader._fetch_state)
    return out


def _wait_idle(srv: SyncServer, timeout: float) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline and srv._downloader.fetches_pending():
        time.sleep(0.02)


SCENARIOS = {
    "crawl": scenario_crawl,
    "resume": scenario_resume,
    "delta": scenario_delta,
    "massdelete": scenario_massdelete,
    "backfill": scenario_backfill,
}


def tuning_constants() -> dict[str, int]:
    """The sidecar's integer settings, so two reports show what differed between them."""
    return {k: v for mod in (records_mod, downloader_mod, server_mod, reading_mod)
            for k, v in vars(mod).items() if k.isupper() and isinstance(v, int)}


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--assets", type=int, default=300_000)
    p.add_argument("--scenarios", default="crawl,resume,delta,massdelete,backfill")
    p.add_argument("--shared", action="store_true",
                   help="crawl: a Shared Library, whose records say which of two members added each photo")
    p.add_argument("--delta", type=int, default=50_000, help="changes in the delta scenario")
    p.add_argument("--mass-delete", type=int, default=150_000, help="permanent removals in massdelete")
    p.add_argument("--typed-masters", action="store_true",
                   help="massdelete reports deleted CPLMaster records instead of tombstones")
    p.add_argument("--kills", type=int, default=4, help="SIGKILLs in the resume scenario")
    p.add_argument("--kill-window", type=float, default=8.0, help="max seconds before each SIGKILL")
    p.add_argument("--churn", type=float, default=0.8, help="%% of the zone added/expunged per restart (resume); "
                   "the mass-delete guard holds more than 5%% deleted over all kills")
    p.add_argument("--child-rpc-ms", type=float, default=0.0, help="simulated query latency in resume children")
    p.add_argument("--backlog", type=int, default=3000)
    p.add_argument("--download-ms", type=float, default=4.0)
    p.add_argument("--rpc-ms", type=float, default=20.0)
    p.add_argument("--seed", type=int, default=7)
    p.add_argument("--json", type=Path, default=None)
    p.add_argument("--keep", action="store_true", help="keep the temporary databases")
    p.add_argument("--record", action="store_true",
                   help="with the usage recording on (diagnostics.record), into the temporary directory")
    p.add_argument("--child-crawl", default=None, help=argparse.SUPPRESS)
    p.add_argument("--epoch", type=int, default=0, help=argparse.SUPPRESS)
    args = p.parse_args(argv)

    if args.child_crawl:
        if args.record:  # into the parent's CHITRA_RECORD_DIR
            from chitra_sync import recording

            recording.start()
        try:
            return _crawl_child(args.child_crawl, args.assets, args.epoch, args.seed, args.churn, args.child_rpc_ms)
        finally:
            if args.record:
                recording.stop()

    report: dict[str, Any] = {
        "assets": args.assets,
        "cpus": os.cpu_count(),
        "python": sys.version.split()[0],
        "sqlite": sqlite3.sqlite_version,
        "load_start": load_avg(),
        "constants": tuning_constants(),
        "results": [],
    }
    root = Path(tempfile.mkdtemp(prefix="chitra-sync-scale-"))
    if args.record:
        from chitra_sync import recording

        os.environ["CHITRA_RECORD_DIR"] = str(root / "recording")
        recording.start()
    try:
        for name in [s.strip() for s in args.scenarios.split(",") if s.strip()]:
            tmp = root / name
            tmp.mkdir()
            print(f"== {name} (load {load_avg()})", file=sys.stderr, flush=True)
            res = SCENARIOS[name](args, tmp)
            report["results"].append(res)
            print(json.dumps(res, indent=1), file=sys.stderr, flush=True)
    finally:
        report["load_end"] = load_avg()
        if args.record:
            recording.stop()
            lines = [ln for f in sorted((root / "recording").glob("*.jsonl")) for ln in f.read_text().splitlines()]
            report["recorded"] = {"lines": len(lines), "bytes": sum(len(ln) + 1 for ln in lines)}
        if not args.keep:
            import shutil

            shutil.rmtree(root, ignore_errors=True)
        else:
            report["kept_dir"] = str(root)
    text = json.dumps(report, indent=1)
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(text + "\n", encoding="utf-8")
    print(text)
    failed = any(r.get("missing") or r.get("extra") or r.get("error") for r in report["results"])
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
