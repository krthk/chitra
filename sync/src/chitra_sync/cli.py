"""Command-line entry point for chitra-sync."""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from . import __version__
from .onlyone import wait_for_turn
from .probe import ProbeResult, default_session_dir, run_probe
from .redact import RedactingTextIO, redact_email, redact_text
from .schema import SchemaError
from .server import SyncServer


def _print_human_report(res: ProbeResult) -> None:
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


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="chitra-sync",
        description="iCloud Photos sync sidecar for Chitra",
    )
    parser.add_argument("--version", action="version", version=f"chitra-sync {__version__}")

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

    serve_cmd = sub.add_parser("serve", help="Run the JSON-lines sync sidecar daemon for Chitra")
    serve_cmd.add_argument("--db", type=Path, required=True, help="Path to SQLite WAL catalog.db")
    serve_cmd.add_argument("--cache-dir", type=Path, required=True, help="Path to two-tier disk cache root")
    serve_cmd.add_argument("--session-dir", type=Path, default=None, help="Directory for iCloud session cookies")
    serve_cmd.add_argument(
        "--downloads-only",
        action="store_true",
        help="Resume the saved session and download what is asked for; refuse everything else",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)

    if args.command == "probe":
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

    if args.command == "serve":
        # Protect the JSON-lines protocol channel and redact all third-party stderr/stdout output.
        proto_out = sys.stdout
        redacted_err = RedactingTextIO(sys.stderr)
        sys.stderr = redacted_err
        sys.stdout = sys.stderr
        try:
            turn = wait_for_turn(args.db.parent, sys.stdin.fileno())
        except OSError as exc:
            redacted_err.write(f"Could not make sure this is the only chitra-sync: {exc.strerror}\n")
            redacted_err.flush()
            if args.downloads_only:
                return 4  # kExitNotLockable in src/syncbridge.cpp
            # The app has to work on a file system without locks too, and there it is alone:
            # the commands' own sidecars are the ones that stay away.
        else:
            if turn is None:
                return 0
        try:
            server = SyncServer(
                db_path=args.db,
                cache_dir=args.cache_dir,
                session_dir=args.session_dir or default_session_dir(),
                out_stream=proto_out,
                err_stream=redacted_err,
                downloads_only=args.downloads_only,
            )
        except SchemaError as exc:
            # The catalog is too new or its upgrade was rolled back: say why, then quit
            # instead of syncing into a schema this version doesn't understand.
            message = redact_text(str(exc))
            proto_out.write(json.dumps({"event": "error", "code": exc.code, "message": message}) + "\n")
            proto_out.flush()
            redacted_err.write(message + "\n")
            redacted_err.flush()
            return 3
        return server.run_forever()

    parser.print_help()
    return 1


if __name__ == "__main__":
    sys.exit(main())
