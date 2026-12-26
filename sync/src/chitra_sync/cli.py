"""Command-line entry point for chitra-sync."""

from __future__ import annotations

import argparse
import json
import os
import signal
import sys
import traceback
from pathlib import Path
from typing import TYPE_CHECKING, Any, TextIO

# `start` and `sync` are short processes beside the server, so what only the others need is imported by them.
if TYPE_CHECKING:
    from .probe import ProbeResult


def _print_human_report(res: ProbeResult) -> None:
    from .redact import redact_email

    print()
    print(f"Chitra iCloud Probe — {redact_email(res.apple_id) if res.apple_id else '(no account)'}")
    print(f"  Session dir     : {res.session_dir}")
    print(f"  Reused session  : {'yes' if res.reused_session else 'no'}")
    print(f"  Trusted session : {'yes' if res.trusted_session else 'no'}")
    if res.requires_2fa_completed:
        print("  2FA completed   : yes")
    if res.pcs_enabled is not None:
        print(f"  PCS enabled     : {'yes' if res.pcs_enabled else 'no'}")
    if res.pcs_service_identities_included is not None:
        print(f"  PCS identities  : {'yes' if res.pcs_service_identities_included else 'no'}")
    if res.adp_blocked:
        print("  ADP web access  : BLOCKED")
    if res.root_error:
        print(f"  Root error      : {res.root_error}")

    for lib in res.libraries:
        print()
        zone_info = f" ({lib.zone_name})" if lib.zone_name else ""
        print(f"Library [{lib.name}] [{lib.kind}]{zone_info}:")
        if lib.error:
            print(f"  ERROR           : {lib.error}")
        if lib.kind == "shared-streams":
            if lib.total_photos is not None:
                print(f"  Shared albums   : {lib.total_photos:,}")
            continue
        if lib.total_photos is not None:
            print(f"  Total items     : {lib.total_photos:,}")
        if lib.favorites_count is not None:
            print(f"  Favorites       : {lib.favorites_count:,}")
        print(f"  Sync token      : {'available' if lib.has_sync_token else 'unavailable'}")
        if lib.indexing_state:
            print(f"  Indexing state  : {lib.indexing_state}")
        if lib.thumb_download_ok is not None:
            status = f"OK ({lib.thumb_download_bytes:,} bytes)" if lib.thumb_download_ok else "FAILED"
            print(f"  Thumb download  : {status}")
        if lib.samples:
            print(f"  Newest {len(lib.samples)} items :")
            for item in lib.samples:
                dims = f"{item.dimensions[0]}x{item.dimensions[1]}" if len(item.dimensions) == 2 else "?"
                live = " [Live]" if item.is_live_photo else ""
                edited = " [Edited JPEG]" if item.has_edited_jpeg else ""
                print(
                    f"    - {item.created or '?'} | {item.item_type}{live}{edited} | "
                    f"{dims} | {item.filename} | versions={','.join(item.versions)}"
                )

    print()
    if res.ok:
        print("RESULT: OK — iCloud Photos CloudKit access works!")
        print("Tip: Run `chitra probe --recheck` in a few hours to confirm unattended session reuse.")
    else:
        print(f"RESULT: FAILED — {res.error or 'Unknown error'}")
        if res.hint:
            print(f"Hint: {res.hint}")


class _Version(argparse.Action):
    """`--version`, which alone needs the version: looking it up costs more than `start` (#661)."""

    def __call__(self, parser: argparse.ArgumentParser, *args: Any) -> None:
        from . import __version__

        print(f"chitra-sync {__version__}")  # on stdout, as argparse's own action
        parser.exit()


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="chitra-sync",
        description="iCloud Photos sync sidecar for Chitra",
    )
    parser.add_argument("--version", action=_Version, nargs=0, help="show program's version number and exit")

    sub = parser.add_subparsers(dest="command", required=True)
    probe_cmd = sub.add_parser("probe", help="Verify Apple ID login, 2FA, ADP status, and CloudKit Photos access")
    probe_cmd.add_argument("--apple-id", help="Apple ID email address (lowercase)")
    probe_cmd.add_argument("--session-dir", type=Path, help="Directory for iCloud session cookies")
    probe_cmd.add_argument(
        "--recheck",
        action="store_true",
        help="Only test reusing an existing cached session (never prompt for password)",
    )
    probe_cmd.add_argument("--samples", type=int, default=5, help="Number of newest items to inspect (default: 5)")
    probe_cmd.add_argument("--json", action="store_true", help="Emit redacted JSON report")

    start_cmd = sub.add_parser("start", help="Start the library's server unless one runs, for Chitra")
    server_cmd = sub.add_parser("server")  # what `start` starts: see starter.py and hub.py
    server_cmd.add_argument("--lock-fd", type=int, required=True)
    sync_cmd = sub.add_parser("sync")  # what a command that read an old catalog starts: see starter.py
    sync_cmd.add_argument("--unless-within", type=float, default=0, help="Not if the last sync was less than this many seconds ago")
    sync_cmd.add_argument("--work-after-close", action="store_true",
                          help="Without Chitra's window, the passes after the sync go on too (icloud.work_after_close)")
    sync_cmd.add_argument("--record", action="store_true", help="Have the server record what it does (diagnostics.record)")
    for cmd in (start_cmd, server_cmd, sync_cmd):
        cmd.add_argument("--db", type=Path, required=True, help="Path to SQLite WAL catalog.db")
        cmd.add_argument("--cache-dir", type=Path, required=True, help="Path to two-tier disk cache root")
        cmd.add_argument("--session-dir", type=Path, default=None, required=cmd is server_cmd, help="Directory for iCloud session cookies")
    return parser


def _make_server(args: argparse.Namespace, out: TextIO, log: TextIO, **kwargs: Any) -> Any:
    """The SyncServer for ``args``, or None once ``out`` says why this catalog can't be served."""
    from .redact import redact_text
    from .schema import SchemaError
    from .server import SyncServer

    try:
        return SyncServer(
            db_path=args.db,
            cache_dir=args.cache_dir,
            session_dir=args.session_dir,
            out_stream=out,
            err_stream=log,
            **kwargs,
        )
    except SchemaError as exc:
        # The catalog is too new or its upgrade was rolled back: say why, then quit
        # instead of syncing into a schema this version doesn't understand.
        message = redact_text(str(exc))
        out.write(json.dumps({"event": "error", "code": exc.code, "message": message}) + "\n")
        out.flush()
        sys.stderr.write(message + "\n")
        sys.stderr.flush()
        return None


def _connect(args: argparse.Namespace) -> int:
    from . import starter
    from .onlyone import default_session_dir

    signal.signal(signal.SIGINT, signal.SIG_DFL)  # Ctrl+C in a command's terminal: no traceback
    args.session_dir = args.session_dir or default_session_dir()
    server_args = ["--db", str(args.db), "--cache-dir", str(args.cache_dir), "--session-dir", str(args.session_dir)]
    if args.command == "sync":
        return starter.ask_for_sync(args.db.parent, server_args, _paths(args), args.unless_within,
                                    args.work_after_close, args.record)
    return starter.start(args.db.parent, server_args)


def _paths(args: argparse.Namespace) -> dict[str, str]:
    return {name: os.path.realpath(getattr(args, name)) for name in ("db", "cache_dir", "session_dir")}


def _run_server(args: argparse.Namespace) -> int:
    """The library's server. Its stdout and stderr lead to the `start` that started it until it
    says "ready"; from then on it logs to its clients."""
    from . import recording
    from .hub import Hub
    from .redact import RedactingTextIO
    from .starter import EXIT_NOT_SHAREABLE

    os.set_inheritable(args.lock_fd, False)
    starter = sys.stdout
    sys.stdout = sys.stderr = RedactingTextIO(sys.stderr)
    try:
        hub = Hub(args.db.parent, _paths(args))
    except OSError as exc:
        sys.stderr.write(f"Could not listen for clients beside the catalog: {exc.strerror}\n")
        sys.stderr.flush()
        return EXIT_NOT_SHAREABLE
    log = RedactingTextIO(hub)
    try:
        server = _make_server(args, starter, log, outlet=hub, app_here=False, on_settled=hub.wake)
        if server is None:
            return 3
        sys.stdout = sys.stderr = log
        try:
            starter.write("ready\n")
            starter.flush()
        except BrokenPipeError:
            pass  # it left meanwhile; another client may come
        nowhere = os.open(os.devnull, os.O_WRONLY)
        os.dup2(nowhere, 1)
        os.dup2(nowhere, 2)
        os.close(nowhere)
        code = 0
        try:
            hub.run(server)
        except Exception as exc:
            traceback.print_exc()
            recording.exception(exc, "hub")
            code = 1
        hub.say_goodbye(code)
        recording.stop()  # os._exit() runs no atexit
        os._exit(code)  # not waiting for threads that still wait for iCloud
    finally:
        hub.close()


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)

    if args.command == "probe":
        from .probe import run_probe
        from .redact import RedactingTextIO

        redacted_err = RedactingTextIO(sys.stderr)
        sys.stderr = redacted_err
        try:
            res = run_probe(
                apple_id=args.apple_id,
                session_dir=args.session_dir,
                recheck_only=args.recheck,
                sample_limit=max(0, args.samples),
            )
            if args.json:
                print(json.dumps(res.to_dict(), indent=2))
            else:
                _print_human_report(res)
            return 0 if res.ok else 1
        finally:
            redacted_err.flush()

    if args.command in ("start", "sync"):
        return _connect(args)
    if args.command == "server":
        return _run_server(args)

    parser.print_help()
    return 1


if __name__ == "__main__":
    sys.exit(main())
