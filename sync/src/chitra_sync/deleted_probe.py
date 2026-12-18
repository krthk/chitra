"""Read-only live probe of iCloud's Recently Deleted (#24).

The Recently Deleted view rests on things only checked against the fake CloudKit in
``sync/tests``: that the ``CPLAssetAndMasterDeletedByExpungedDate`` index answers in every
zone (pyicloud offers it for the Personal library only), that it pages by rank, what
``dateExpunged`` holds, and that a deleted record still carries what a thumbnail needs.
This probe asks the signed-in account, through the cached session, and writes nothing to
iCloud or to Chitra's catalog. It never signs in or prompts.

``./bin/qa live-probe --recently-deleted`` runs it after the read-only recheck. The report
holds field names, CloudKit types and yes/no answers only: no record name, file name, date,
count, zone owner or token. Put a few photos in Recently Deleted first (in the Personal
library and, if there is one, the Shared Library), or most answers are "no records".

What it cannot answer, because it would take a write and a wait: what changes/zone sends
when a photo is removed for good, and whether isDeleted = 0 restores one.
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import sys
from pathlib import Path
from typing import Any, Callable

from pyicloud.common.cloudkit.models import CKZoneIDReq
from pyicloud.services.photos.constants import DirectionEnum, ListTypeEnum
from pyicloud.services.photos.queries import list_query

from .redact import RedactingTextIO

SAMPLE = 20  # records looked at per zone
# iCloud keeps a deleted photo 30 days, "up to 40" by Apple's own wording.
KEPT_DAYS = (29, 41)
THUMB_FIELDS = ("resJPEGThumbRes", "resJPEGThumbFingerprint")


def _field_type(record: Any, name: str) -> str | None:
    """The CloudKit type of a field as sent, or None when the record lacks it."""
    fields = getattr(record, "fields", None)
    field = fields.get_field(name) if fields is not None and hasattr(fields, "get_field") else None
    if field is None:
        return None
    return str(getattr(field, "type", None) or type(getattr(field, "value", field)).__name__)


def _value(record: Any, name: str) -> Any:
    fields = getattr(record, "fields", None)
    return fields.get_value(name) if fields is not None and hasattr(fields, "get_value") else None


def _ms(value: Any) -> float | None:
    if isinstance(value, dt.datetime):
        return value.timestamp() * 1000
    return float(value) if type(value) in (int, float) else None


def _all(answers: list[bool]) -> str:
    """yes / no / mixed over the sampled records; 'no records' when there were none."""
    if not answers:
        return "no records"
    return "yes" if all(answers) else "no" if not any(answers) else "mixed"


def _error(exc: Exception) -> str:
    payload = getattr(exc, "payload", None)
    code = payload.get("serverErrorCode") if isinstance(payload, dict) else None
    return str(code or getattr(exc, "status", None) or type(exc).__name__)


def probe_zone(lib: Any, now_ms: float) -> dict[str, Any]:
    """Everything asked of one zone. Reads only: records/query and records/lookup."""
    zone = CKZoneIDReq(**lib.zone_id)
    client = lib._client

    def page(offset: int) -> list[Any]:
        query = list_query(list_type=ListTypeEnum.DELETED, direction=DirectionEnum.ASCENDING, offset=offset)
        return list(client.query(query=query, zone_id=zone, results_limit=SAMPLE * 2).records)

    out: dict[str, Any] = {"index_answers": "no"}
    try:
        records = page(0)
    except Exception as exc:
        out["index_error"] = _error(exc)
        return out
    out["index_answers"] = "yes"
    assets = [r for r in records if getattr(r, "recordType", None) == "CPLAsset"]
    masters = [r for r in records if getattr(r, "recordType", None) == "CPLMaster"]
    out["has_records"] = "yes" if assets else "no"
    out["masters_come_with_assets"] = _all([bool(masters)] if assets else [])
    out["record_types"] = sorted({str(getattr(r, "recordType", None)) for r in records})
    if not assets:
        return out

    out["field_types"] = {name: _field_type(assets[0], name)
                          for name in ("isDeleted", "isExpunged", "dateExpunged", "isHidden", *THUMB_FIELDS)}
    out["every_record_is_deleted"] = _all([_value(r, "isDeleted") == 1 for r in assets])
    out["any_record_is_expunged"] = "yes" if any(_value(r, "isExpunged") for r in assets) else "no"
    dates = [_ms(_value(r, "dateExpunged")) for r in assets]
    out["dateExpunged_present"] = _all([d is not None for d in dates])
    known = [d for d in dates if d is not None]
    day = 86_400_000
    out["dateExpunged_in_the_future"] = _all([d > now_ms for d in known])
    out["dateExpunged_within_41_days_ahead"] = _all([now_ms < d <= now_ms + KEPT_DAYS[1] * day for d in known])
    # If it is the removal time, it sits about 30 days after the record last changed (the
    # delete); if it is the deletion time, it sits at that change.
    gaps = [(d - m) / day for r, d in zip(assets, dates)
            if d is not None and (m := _ms(getattr(getattr(r, "modified", None), "timestamp", None))) is not None]
    out["dateExpunged_29_to_41_days_after_last_change"] = _all([KEPT_DAYS[0] <= g <= KEPT_DAYS[1] for g in gaps])
    out["dateExpunged_within_a_day_of_last_change"] = _all([abs(g) <= 1 for g in gaps])
    out["sorted_by_dateExpunged_ascending"] = _all([known == sorted(known)] if len(known) > 1 else [])
    # An unedited photo's thumbnail is on its CPLMaster; an edited one's on the asset.
    by_name = {r.recordName: r for r in masters}

    def has_thumbnail(asset: Any) -> bool:
        ref = _value(asset, "masterRef")
        master = by_name.get(getattr(ref, "recordName", None))
        return any(all(_field_type(r, f) for f in THUMB_FIELDS) for r in (asset, master) if r is not None)

    out["thumbnail_fields_present"] = _all([has_thumbnail(r) for r in assets])

    try:  # paging by rank: a page starting past the first one's records differs from it
        later = [r for r in page(len(assets)) if getattr(r, "recordType", None) == "CPLAsset"]
        first = {r.recordName for r in assets}
        out["second_page_repeats_first"] = "yes" if any(r.recordName in first for r in later) else "no"
        out["second_page_empty"] = "no" if later else "yes"
    except Exception as exc:
        out["second_page_error"] = _error(exc)

    try:  # the changes/zone path reads records by name: does a lookup say the same?
        found = [r for r in client.lookup(record_names=[assets[0].recordName], zone_id=zone).records
                 if getattr(r, "recordType", None) == "CPLAsset"]
        out["lookup_finds_deleted_record"] = "yes" if found else "no"
        if found:
            out["lookup_field_types"] = {name: _field_type(found[0], name)
                                         for name in ("isDeleted", "isExpunged", "dateExpunged")}
    except Exception as exc:
        out["lookup_error"] = _error(exc)
    return out


def run(libraries: dict[str, Any], now_ms: float) -> dict[str, Any]:
    zones: dict[str, Any] = {}
    shared = 0
    for key, lib in libraries.items():
        if key == "root":
            label = "personal"
        else:  # never the zone's name: number them
            shared += 1
            label = f"shared-library-{shared}"
        zones[label] = probe_zone(lib, now_ms)
    return {"probe": "recently-deleted", "issue": 24, "writes": "none",
            "ok": bool(zones) and all(z["index_answers"] == "yes" and not any(k.endswith("_error") for k in z)
                                      for z in zones.values()),
            "zones": zones}


def open_libraries(session_dir: Path, *, service_factory: Callable[..., Any] | None = None) -> dict[str, Any]:
    """Every library zone through the cached session: never signs in, never prompts."""
    from pyicloud import PyiCloudService

    from .probe import _discover_libraries, load_saved_apple_id, reuse_cached_session

    apple_id = load_saved_apple_id(session_dir)
    if not apple_id:
        raise RuntimeError("No saved Apple ID. Sign in with Chitra first.")
    api = (service_factory or PyiCloudService)(apple_id, password=None, cookie_directory=str(session_dir),
                                               authenticate=False)
    if not reuse_cached_session(api):
        raise RuntimeError("No valid cached iCloud session. Sign in with Chitra first.")
    return _discover_libraries(api.photos)


def main(argv: list[str] | None = None, *, env: dict[str, str] | None = None,
         open_libraries_fn: Callable[[Path], dict[str, Any]] | None = None) -> int:
    from .probe import default_session_dir

    parser = argparse.ArgumentParser(prog="python -m chitra_sync.deleted_probe", description=__doc__.split("\n\n")[0])
    parser.add_argument("--report", type=Path, required=True, help="Where to write the JSON report (new file)")
    parser.add_argument("--session-dir", type=Path, default=None, help="The cached iCloud session")
    args = parser.parse_args(argv)
    env = dict(os.environ) if env is None else env
    for var in ("CI", "GITHUB_ACTIONS", "CHITRA_QA_IN_CONTAINER", "CHITRA_OFFLINE"):
        if env.get(var):
            print(f"Refusing to contact iCloud ({var} is set).", file=sys.stderr)
            return 2

    real_err = sys.stderr
    sys.stderr = RedactingTextIO(real_err)  # pyicloud's own logging included
    try:
        try:
            libraries = (open_libraries_fn or open_libraries)(args.session_dir or default_session_dir())
            report = run(libraries, dt.datetime.now(dt.timezone.utc).timestamp() * 1000)
        except Exception as exc:
            report = {"probe": "recently-deleted", "issue": 24, "writes": "none", "ok": False, "zones": {},
                      "stopped": type(exc).__name__}  # never its text: that can hold a path
        text = json.dumps(report, indent=2)
        with os.fdopen(os.open(args.report, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "w") as out:
            out.write(text + "\n")
        print(text)
        return 0 if report["ok"] else 1
    finally:
        sys.stderr.flush()
        sys.stderr = real_err


if __name__ == "__main__":
    raise SystemExit(main())
