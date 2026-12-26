"""Posting files to an iCloud Shared Album and taking posts out of it, through the
``sharedstreams`` web API icloud.com uses.

A post reaches other people, who may have seen it before it is taken back, so nothing here is ever
sent twice: a request that failed may have been taken, and whoever called decides what to do.

Known from pyicloud's code: its session raises ``PyiCloudAPIResponseException`` with the answer
attached for an HTTP error, other types for a session or account that needs signing in again,
and never resends; ``PhotosUploader.send_bytes`` refuses a URL that isn't HTTPS. Its error text
quotes the answer's body, and the errors it chains quote the whole URL.

Read from icloud.com's script and confirmed on a real account (2026-12-25, #632): the endpoints,
bodies and answers below, the date format, and that the byte upload answers with the same receipt
as a library upload. A JPEG, a HEIC and a MOV were taken and done within seconds. iCloud keeps a
reduced copy (a 4000 px wide JPEG came back 2138 px wide; the HEIC as a JPEG, the MOV as MPEG-4)
and leaves the file's EXIF in it, the location included: whoever posts decides what the file says.
iCloud answers "deleted" also for a post that is gone already or never was (2026-12-26, #669), so its
answer doesn't prove that the user may delete a post: whoever calls ``delete_assets`` checks that.

Still only from the script: what the HTTP statuses mean and where an answer carries code 4036.
"""

import time
import uuid
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable
from urllib.parse import urlencode

from pyicloud.common.cloudkit.client import CloudKitApiError
from pyicloud.exceptions import PyiCloudAPIResponseException
from pyicloud.services.photos.upload import PhotosUploader, _local_time_zone

Timeout = tuple[float, float]  # connect, read
JSON_TIMEOUT: Timeout = (10.0, 60.0)
DELETE_BATCH = 100  # posts to give one delete_assets

IN_PROGRESS = "IN_PROGRESS"
UNKNOWN = "UNKNOWN"
JOB_STATUSES = (IN_PROGRESS, "COMPLETED", "ERROR", UNKNOWN)
ALBUM_FULL_CODE = "4036"
# The session is lost, which says nothing about the album: the sidecar handles these itself.
SESSION_LOST_STATUSES = frozenset({401, 421, 450})
REFUSALS = {404: "album_gone", 415: "unsupported", 429: "busy", 503: "busy"}


class SharedAlbumRefused(Exception):
    """iCloud turned the request down. ``code`` is one of: not_allowed, album_full, album_gone,
    unsupported, busy, refused."""

    def __init__(self, code: str, status: int) -> None:
        super().__init__(f"iCloud refused the Shared Album change: {code} (HTTP {status})")
        self.code = code


class PostNotSent(Exception):
    """``post_file``'s ``before_commit`` said no: the request that makes the post was never sent."""


@dataclass(frozen=True)
class Posted:
    asset_guid: str
    job_id: str


@dataclass(frozen=True)
class JobStatus:
    status: str  # one of JOB_STATUSES
    reason: str = ""
    progress: float | None = None


def may_post(album: Any) -> bool:
    """Whether icloud.com would offer to post here: our own album, or one open to subscribers, if
    it takes uploads from the web. An album that doesn't say takes none: every listing asks this,
    and must not fail over it."""
    def says_yes(name: str) -> bool:  # iCloud says "1" or "0", and "0" is truthy
        return str(getattr(album, name, "")).lower() in ("1", "true")

    return says_yes("is_web_upload_supported") and (
        getattr(album, "sharing_type", None) == "owned" or says_yes("allow_contributions"))


def _now() -> str:
    """The time as ISO 8601 in UTC, which iCloud takes."""
    return datetime.now(timezone.utc).isoformat(timespec="milliseconds").replace("+00:00", "Z")


def _require(authorize: Callable[[], bool]) -> None:
    if not authorize():
        raise ValueError("iCloud writes unavailable")


def _call(service: Any, album_location: str, endpoint: str, body: dict[str, Any], timeout: Timeout) -> Any:
    """One request to the album's host; returns the JSON it answers with."""
    response = service.session.post(f"{album_location}{endpoint}?{urlencode(service.params)}", json=body,
                                    headers={"Content-Type": "text/plain"}, timeout=timeout)
    try:
        return response.json()
    except ValueError:  # the error it replaces holds the whole answer
        raise ValueError(f"{endpoint} answered with something other than JSON") from None


def _says_album_full(body: Any) -> bool:
    """Whether a 403's body carries the code for an album at its limit, at any depth: the
    body's shape isn't known."""
    if isinstance(body, list):
        return any(map(_says_album_full, body))
    if not isinstance(body, dict):
        return False
    return (any(str(body.get(key)) == ALBUM_FULL_CODE for key in ("code", "errorCode", "serverErrorCode", "error"))
            or any(map(_says_album_full, body.values())))


def _refusal(exc: PyiCloudAPIResponseException) -> SharedAlbumRefused | None:
    """What an HTTP error says about the post or deletion, or None if it isn't iCloud turning it down."""
    if exc.response is None:  # no answer came
        return None
    status = exc.response.status_code
    if status == 403:
        try:
            full = _says_album_full(exc.response.json())
        except ValueError:
            full = False
        return SharedAlbumRefused("album_full" if full else "not_allowed", status)
    if status in REFUSALS:
        return SharedAlbumRefused(REFUSALS[status], status)
    if 400 <= status < 500 and status not in SESSION_LOST_STATUSES:
        return SharedAlbumRefused("refused", status)
    return None


def _without_body(exc: PyiCloudAPIResponseException) -> PyiCloudAPIResponseException:
    """The same error, its text no longer quoting iCloud's answer, which may repeat the upload
    URL or the receipt. Raise it ``from None``: the errors it chains quote the URL too."""
    status = exc.response.status_code if exc.response is not None else None
    # pyicloud's words for a lost session, which the sidecar looks for.
    text = "Authentication required for Account." if status in SESSION_LOST_STATUSES else "Request failed to iCloud"
    exc.args = (f"{text} ({status})" if status else text,)
    return exc


def _post_call(service: Any, album_location: str, endpoint: str, body: dict[str, Any], timeout: Timeout) -> Any:
    """``_call`` for the steps of a post and for a deletion, where an HTTP error can be iCloud turning it down."""
    try:
        return _call(service, album_location, endpoint, body, timeout)
    except PyiCloudAPIResponseException as exc:
        raise (_refusal(exc) or _without_body(exc)) from None


def _send_bytes(service: Any, url: str, path: Path, timeout: Timeout) -> dict[str, Any]:
    """Send the file to its upload URL, a secret; returns the receipt, another one."""
    uploader = PhotosUploader(session=service.session, base_url="", base_params={}, timeout=timeout)
    try:
        receipt = uploader.send_bytes(url, path)
    except CloudKitApiError as exc:  # not HTTPS, or no receipt in the answer
        raise ValueError(str(exc)) from None
    except PyiCloudAPIResponseException as exc:
        raise _without_body(exc) from None
    return receipt.model_dump(mode="json", exclude_none=True)


def new_guid() -> str:
    """A name for a post or a batch, as icloud.com makes them."""
    return str(uuid.uuid4()).upper()


def post_file(service: Any, album_location: str, album_guid: str, path: Path, *, batch_guid: str, asset_guid: str,
              filename: str = "", authorize: Callable[[], bool] = lambda: True,
              before_commit: Callable[[], bool] | None = None, timeout: Timeout = (10.0, 300.0)) -> Posted:
    """Post one file to a Shared Album. iCloud then processes it as a job (``wait_for_jobs``).

    ``batch_guid`` is shared by the files of one user action. ``asset_guid`` names the post
    (``new_guid``); the caller chooses it, so that it still knows which post to look for or delete
    after a failure. ``filename`` is the name iCloud gets, by default the file's own.

    Raises ``SharedAlbumRefused`` when iCloud turns the post down, also as busy, which doesn't
    prove nothing was posted. Any other error from the last request, webputasset, leaves that
    open too: it is sent once and never again. Until then nothing is posted: an upload URL and
    bytes sent to it make no post. ``before_commit`` is asked right before webputasset; with False
    it isn't sent, and ``PostNotSent`` is raised.
    """
    _require(authorize)
    answer = _post_call(service, album_location, "webgetuploadurl",
                        {"albumguid": album_guid, "filesize": path.stat().st_size}, timeout)
    url = answer.get("uploadurl") if isinstance(answer, dict) else None
    if not isinstance(url, str) or not url:
        raise ValueError("webgetuploadurl answered without an upload URL")

    _require(authorize)
    receipt = _send_bytes(service, f"{url}&chunker=FIXED", path, timeout)

    now = _now()
    body = {
        "albumguid": album_guid,
        "assetguid": asset_guid,
        "filename": filename or path.name,
        "collectionmetadata": {"batchDateCreated": now, "dateCreated": now, "batchGUID": batch_guid},
        "singlefileupload": receipt,
        "localtimezoneid": _local_time_zone()[0],
    }
    _require(authorize)
    if before_commit is not None and not before_commit():
        raise PostNotSent()
    answer = _post_call(service, album_location, "webputasset", body, timeout)
    job_id = answer.get("uploadjobid") if isinstance(answer, dict) else None
    if not isinstance(job_id, str) or not job_id:
        raise ValueError("webputasset answered without an upload job")
    return Posted(asset_guid=str(answer.get("assetguid") or asset_guid), job_id=job_id)


def upload_status(service: Any, album_location: str, job_ids: list[str], *,
                  timeout: Timeout = JSON_TIMEOUT) -> dict[str, JobStatus]:
    """How far iCloud is with each job. One its answer leaves out is left out here too."""
    if not job_ids:
        return {}
    answer = _call(service, album_location, "webuploadstatus", {"uploadjobids": list(job_ids)}, timeout)
    if not isinstance(answer, list):
        raise ValueError("webuploadstatus answered with something other than a list")
    found: dict[str, JobStatus] = {}
    for job in answer:
        if not isinstance(job, dict) or job.get("uploadjobid") not in job_ids:
            continue
        status, progress = job.get("status"), job.get("progress")
        found[job["uploadjobid"]] = JobStatus(
            status=status if status in JOB_STATUSES else UNKNOWN,
            reason=str(job.get("reason") or ""),
            progress=float(progress) if type(progress) in (int, float) else None)
    return found


def wait_for_jobs(service: Any, album_location: str, job_ids: list[str], *, timeout_s: float,
                  interval_s: float = 2.0, sleep: Callable[[float], None] = time.sleep,
                  clock: Callable[[], float] = time.monotonic,
                  authorize: Callable[[], bool] = lambda: True) -> dict[str, JobStatus]:
    """Poll until every job is done or ``timeout_s`` passed; returns the last status of each.

    A job iCloud hasn't reported yet is waited for like one in progress, and is ``UNKNOWN`` if it
    never is. A job's ``ERROR`` is an answer; only a poll that itself fails raises.
    """
    deadline = clock() + timeout_s
    found: dict[str, JobStatus] = {}
    pending = list(job_ids)
    while pending:
        _require(authorize)
        found.update(upload_status(service, album_location, pending))
        pending = [job for job in pending if job not in found or found[job].status == IN_PROGRESS]
        left = deadline - clock()
        if left <= 0:
            break
        if pending:
            sleep(min(interval_s, left))
    return {job: found.get(job, JobStatus(UNKNOWN)) for job in job_ids}


def caller_id(service: Any, base_url: str) -> str:
    """The user's id as posts name it in ``contributedBy``, or "" if iCloud doesn't say.
    ``base_url`` is that of the account's Shared Albums, up to the endpoint's name."""
    answer = _call(service, base_url, "webgetalbumslist", {}, JSON_TIMEOUT)
    if not isinstance(answer, dict):
        raise ValueError("webgetalbumslist answered with something other than an object")
    return str(answer.get("callerId") or "")


def delete_assets(service: Any, album_location: str, album_guid: str, asset_guids: list[str], *,
                  timeout: Timeout = JSON_TIMEOUT) -> dict[str, bool]:
    """Take posts out of the album, for everyone in it; returns whether iCloud deleted each one. One
    its answer leaves out, or says nothing clear about, is left out here too.

    Raises ``SharedAlbumRefused`` when iCloud turns the request down, also as busy, which doesn't
    prove that nothing was deleted. Any other error leaves that open too.
    """
    if not asset_guids:
        return {}
    answer = _post_call(service, album_location, "deleteassets",
                        {"albumguid": album_guid, "assets": list(asset_guids)}, timeout)
    if not isinstance(answer, list):
        raise ValueError("deleteassets answered with something other than a list")
    answers = {str(item.get("assetguid")): item["success"] == "1" for item in answer
               if isinstance(item, dict) and item.get("success") in ("0", "1")}
    return {guid: answers[guid] for guid in asset_guids if guid in answers}
