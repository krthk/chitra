"""iCloud Photos authentication and CloudKit library capability probe."""

from __future__ import annotations

import getpass
import os
import sys
import threading
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any, Callable, TextIO

from pyicloud import PyiCloudService
from pyicloud.exceptions import (
    PyiCloud2FARequiredException,
    PyiCloudAccountLockedException,
    PyiCloudAPIResponseException,
    PyiCloudAuthRequiredException,
    PyiCloudConnectionException,
    PyiCloudException,
    PyiCloudFailedLoginException,
    PyiCloudPCSTimeoutException,
    PyiCloudSecurityKeyException,
    PyiCloudSecurityKeyTimeoutException,
    PyiCloudServiceNotActivatedException,
    PyiCloudTrustedDevicePromptException,
    PyiCloudTrustedDeviceVerificationException,
)
from pyicloud.services.photos.constants import PRIMARY_ZONE, DirectionEnum
from pyicloud.services.photos.exceptions import PhotosAuthError
from pyicloud.services.photos.service import PhotoLibrary

from .onlyone import default_session_dir
from .redact import redact_email, redact_path, redact_text

KEYRING_SERVICE = "chitra.icloud"
KEYRING_APPLE_ID_USER = "apple_id"
APPLE_ID_FILE = "apple-id"  # in the session folder


def _owns_keyring_entry(session_dir: Path) -> bool:
    """Older versions kept the Apple ID in the keyring, one entry for the whole desktop.

    It belongs to the default session folder: a sidecar on any other folder (a test, a QA
    run) must not read it, and above all not delete it.
    """
    return session_dir.resolve() == default_session_dir().resolve()


def load_saved_apple_id(session_dir: Path) -> str | None:
    """The last-used Apple ID: from the session folder, else where older versions kept it."""
    try:
        return (session_dir / APPLE_ID_FILE).read_text(encoding="utf-8").strip() or None
    except (OSError, ValueError):
        pass
    if not _owns_keyring_entry(session_dir):
        return None
    try:
        import keyring

        val = keyring.get_password(KEYRING_SERVICE, KEYRING_APPLE_ID_USER)
        return val.strip().lower() if val else None
    except Exception:
        return None


def save_apple_id(apple_id: str, session_dir: Path) -> None:
    """Remember the Apple ID (never the password) beside the session it belongs to.

    Kept apart, as in a keyring, one could vanish without the other: a valid session that
    nobody can resume looks signed out.
    """
    apple_id = apple_id.strip().lower()
    path = session_dir / APPLE_ID_FILE
    try:
        if path.read_text(encoding="utf-8") == apple_id:
            return
    except (OSError, ValueError):
        pass
    path.unlink(missing_ok=True)
    with os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "w", encoding="utf-8") as file:
        file.write(apple_id)


def clear_saved_apple_id(session_dir: Path) -> None:
    """Forget the Apple ID, including one an older version left in the keyring."""
    (session_dir / APPLE_ID_FILE).unlink(missing_ok=True)
    if not _owns_keyring_entry(session_dir):
        return
    try:
        import keyring

        keyring.delete_password(KEYRING_SERVICE, KEYRING_APPLE_ID_USER)
    except Exception:
        pass  # no keyring, or nothing in it


@dataclass
class SamplePhoto:
    id: str
    filename: str
    item_type: str
    is_live_photo: bool
    created: str | None
    dimensions: list[int]
    versions: list[str]
    has_thumb: bool
    has_edited_jpeg: bool


@dataclass
class LibraryReport:
    name: str
    kind: str
    zone_name: str | None
    total_photos: int | None
    favorites_count: int | None
    has_sync_token: bool
    indexing_state: str | None
    samples: list[SamplePhoto] = field(default_factory=list)
    thumb_download_ok: bool | None = None
    thumb_download_bytes: int | None = None
    error: str | None = None


@dataclass
class ProbeResult:
    ok: bool
    apple_id: str
    reused_session: bool = False
    trusted_session: bool = False
    requires_2fa_completed: bool = False
    pcs_enabled: bool | None = None
    pcs_service_identities_included: bool | None = None
    adp_blocked: bool = False
    session_dir: str = ""
    root_error: str | None = None
    libraries: list[LibraryReport] = field(default_factory=list)
    error: str | None = None
    hint: str | None = None

    def to_dict(self) -> dict[str, Any]:
        data = asdict(self)
        data["apple_id"] = redact_email(self.apple_id)
        data["session_dir"] = redact_path(self.session_dir)
        return data


def _extract_zone_name(library: Any) -> str | None:
    for attr in ("zone_id", "zone_name", "_zone_id"):
        val = getattr(library, attr, None)
        if isinstance(val, dict) and "zoneName" in val:
            return str(val["zoneName"])
        if isinstance(val, str) and val:
            return val
    return None


def _inspect_library(name: str, library: Any, sample_limit: int = 5) -> LibraryReport:
    is_shared_stream = type(library).__name__ == "PhotoStreamLibrary" or not hasattr(library, "all")
    report = LibraryReport(
        name=name,
        kind="shared-streams" if is_shared_stream else str(getattr(library, "scope", "cloudkit")),
        zone_name=_extract_zone_name(library),
        total_photos=None,
        favorites_count=None,
        has_sync_token=False,
        indexing_state=None,
    )

    if is_shared_stream:
        try:
            albums = getattr(library, "albums", {})
            report.total_photos = len(albums)
        except Exception as exc:
            report.error = redact_text(f"Failed to read shared streams: {exc}")
        return report

    try:
        indexing = getattr(library, "indexing_state", None)
        report.indexing_state = str(indexing) if indexing is not None else None
    except Exception:
        pass

    try:
        token = getattr(library, "current_sync_token", None)
        report.has_sync_token = bool(token)
    except Exception:
        report.has_sync_token = False

    try:
        all_album = library.all
        report.total_photos = len(all_album)
    except Exception as exc:
        report.error = redact_text(f"Failed to read All Photos: {exc}")
        return report

    try:
        albums = getattr(library, "albums", {})
        if "Favorites" in albums:
            report.favorites_count = len(albums["Favorites"])
    except Exception:
        report.favorites_count = None

    try:
        first_thumb_asset = None
        # In CloudKit's CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted index,
        # rank 0 is the newest item, so ASCENDING from offset 0 yields newest-first.
        get_at = getattr(all_album, "_get_photos_at", None)
        if callable(get_at) and sample_limit > 0:
            sample_iter = get_at(0, DirectionEnum.ASCENDING, max(sample_limit, 10))
        else:
            sample_iter = all_album.photos

        for idx, asset in enumerate(sample_iter):
            if idx >= sample_limit:
                break
            versions_dict = getattr(asset, "versions", {}) or {}
            version_keys = sorted(str(k) for k in versions_dict.keys())
            has_thumb = "thumb" in versions_dict
            has_edited = any(k in versions_dict for k in ("medium", "adjusted", "fullsize"))
            created = getattr(asset, "created", None) or getattr(asset, "asset_date", None)
            dims_raw = getattr(asset, "dimensions", None)
            dims = [int(d) for d in dims_raw] if dims_raw and len(dims_raw) == 2 else []

            report.samples.append(
                SamplePhoto(
                    id=str(getattr(asset, "id", "")),
                    filename=str(getattr(asset, "filename", "")),
                    item_type=str(getattr(asset, "item_type", "unknown")),
                    is_live_photo=bool(getattr(asset, "is_live_photo", False)),
                    created=created.isoformat() if hasattr(created, "isoformat") else (str(created) if created else None),
                    dimensions=dims,
                    versions=version_keys,
                    has_thumb=has_thumb,
                    has_edited_jpeg=has_edited,
                )
            )
            if first_thumb_asset is None and has_thumb:
                first_thumb_asset = asset

        if first_thumb_asset is not None:
            try:
                resp = first_thumb_asset.download("thumb")
                if resp is not None:
                    content = resp.content if hasattr(resp, "content") else bytes(resp)
                    report.thumb_download_ok = len(content) > 0
                    report.thumb_download_bytes = len(content)
                else:
                    report.thumb_download_ok = False
            except Exception as exc:
                report.thumb_download_ok = False
                report.error = redact_text(f"Thumbnail download failed: {exc}")
    except Exception as exc:
        report.error = redact_text(f"Failed to sample recent photos: {exc}")

    return report


def _discover_libraries(photos: Any, previous: dict[str, Any] | None = None,
                        unlisted: list[Exception] | None = None) -> dict[str, Any]:
    """Discover CloudKit photo zones directly (bypassing CheckIndexingState failures).

    Apple can report CheckIndexingState=FAILED on PrimarySync for an unrelated
    album-relation index while asset queries and SharedSync-* zones work fine.
    Discovering zones via zones_list() and opening each with check_indexing=False
    reliably finds both PrimarySync and iCloud Shared Libraries.

    The account's own PrimarySync opens as pyicloud opens it, without the owner that
    zones_list() reports: pyicloud reads an owner as someone else's zone, and refuses
    to create albums in it. The private database holds only the account's own zones,
    so both name the same zone. Shared-library zones keep their owner.

    A scope whose listing fails other than by a refusal keeps its ``previous`` libraries
    (those opened through this same ``photos`` and the scope's client, so never another
    session's). A scope that lists, or a shared database that refuses because the account
    has none, replaces them, so a removed zone still goes. While any library is discovered
    or kept that is the result; only with none does pyicloud's own ``photos.libraries`` answer.
    ``unlisted`` gets the errors of the listings that failed.
    """
    discovered: dict[str, Any] = {}
    private_client = getattr(photos, "_private_client", None)
    shared_client = getattr(photos, "_shared_client", None)

    scopes = [
        (scope_label, client)
        for scope_label, client in (("private", private_client), ("shared-library", shared_client))
        if client is not None and hasattr(client, "zones_list")
    ]

    def _list_scope(client: Any) -> tuple[Any | None, Exception | None]:
        from .reading import _retry_transient

        try:
            return _retry_transient(client.zones_list), None
        except Exception as exc:
            return None, exc

    if len(scopes) > 1:
        # Use daemon threads rather than ThreadPoolExecutor so a stalled shared zones/list
        # cannot hold up process exit (e.g. `chitra-sync probe`) after a private refusal.
        results: list[tuple[Any | None, Exception | None] | None] = [None] * len(scopes)

        def _worker(idx: int, client: Any) -> None:
            results[idx] = _list_scope(client)

        threads = [
            threading.Thread(target=_worker, args=(idx, client), name=f"chitra-zones-{label}", daemon=True)
            for idx, (label, client) in enumerate(scopes)
        ]
        for t in threads:
            t.start()
        # Wait for the private scope first so a definitive session refusal ends discovery
        # immediately without waiting for a stalled shared-database zones/list request.
        threads[0].join()
        first_resp, first_exc = results[0] or (None, None)
        if first_exc is not None and isinstance(
            first_exc, (PyiCloudPCSTimeoutException, PyiCloudAuthRequiredException, PhotosAuthError)
        ):
            if scopes[0][0] == "private" or not isinstance(first_exc, PhotosAuthError):
                raise first_exc
        for t in threads[1:]:
            t.join()
        scope_results = [r or (None, None) for r in results]
    else:
        scope_results = [_list_scope(client) for _, client in scopes]

    for (scope_label, client), (zones_resp, exc) in zip(scopes, scope_results):
        if exc is not None:
            if isinstance(exc, (PyiCloudPCSTimeoutException, PyiCloudAuthRequiredException)):
                raise exc
            if isinstance(exc, PhotosAuthError):
                if scope_label == "private":  # the session is refused; the shared database may just be empty
                    raise exc
                # no shared database to list: nothing is open there any more
                continue
            if unlisted is not None:
                unlisted.append(exc)
            for key, lib in (previous or {}).items():
                if getattr(lib, "service", None) is photos and getattr(lib, "_client", None) is client:
                    discovered.setdefault(key, lib)  # private first, as for listed zones
            continue
        for zone in getattr(zones_resp, "zones", []) or []:
            if getattr(zone, "deleted", False):
                continue
            zone_id = zone.zoneID.model_dump(exclude_none=True)
            zone_name = str(zone.zoneID.zoneName)
            # Only open genuine Apple Photos zones (PrimarySync and SharedSync-*).
            is_primary = zone_name == "PrimarySync"
            is_shared = zone_name.startswith("SharedSync") or scope_label == "shared-library"
            if not is_primary and not is_shared:
                continue
            key = "root" if is_primary else f"shared:{zone_name}"
            if key in discovered:
                continue
            if is_primary and not is_shared:
                zone_id = dict(PRIMARY_ZONE)
            lib = PhotoLibrary(
                photos,
                zone_id=zone_id,
                client=client,
                scope="shared-library" if is_shared else "private",
                check_indexing=False,
            )
            if getattr(zone, "syncToken", None):
                lib.current_sync_token = zone.syncToken
            discovered[key] = lib

    if discovered:
        # Never pyicloud's own map beside kept libraries: with the listings failing it
        # holds the root library at most, and would drop the Shared Library.
        return discovered
    return dict(getattr(photos, "libraries", {}) or {})


def _ensure_private_dir(path: Path) -> None:
    path.mkdir(mode=0o700, parents=True, exist_ok=True)
    os.chmod(path, 0o700)


def reuse_cached_session(api: Any) -> bool:
    """Whether the session saved on disk still signs ``api`` in.

    Raises PyiCloudConnectionException when iCloud can't be reached. pyicloud's own
    ``_try_reuse_cached_session`` does the same checks but calls that an invalid session.
    """
    if not api.session.data.get("session_token"):
        return False
    api.data = api._validate_token()
    if not api.is_trusted_session:
        return False
    api._update_state()
    return True


def authenticate_with_password(api: Any) -> None:
    """Sign ``api`` in with its password.

    pyicloud's ``authenticate()`` tries the saved session token first, so while that is valid
    it accepts any password. A sign-in that fails puts the token back: a typo must not end a
    working session.
    """
    token = api.session.data.pop("session_token", None)
    try:
        api.authenticate()
    except Exception:
        if token and not api.session.data.get("session_token"):
            api.session.data["session_token"] = token
            api.session._save_session_data()
        raise


def run_probe(
    *,
    apple_id: str | None = None,
    session_dir: Path | None = None,
    recheck_only: bool = False,
    sample_limit: int = 5,
    service_factory: Callable[..., Any] | None = None,
    input_fn: Callable[[str], str] = input,
    password_fn: Callable[[str], str] = getpass.getpass,
    err_stream: TextIO = sys.stderr,
    save_apple_id_fn: Callable[[str], Any] | None = None,
    load_apple_id_fn: Callable[[], str | None] | None = None,
) -> ProbeResult:
    """Authenticate against iCloud and verify Photos CloudKit access."""
    factory = service_factory or PyiCloudService
    resolved_dir = session_dir or default_session_dir()
    _ensure_private_dir(resolved_dir)

    resolved_apple_id = (apple_id or "").strip().lower()
    if not resolved_apple_id:
        saved = load_apple_id_fn() if load_apple_id_fn else load_saved_apple_id(resolved_dir)
        if saved and recheck_only:
            resolved_apple_id = saved
        elif saved:
            prompt = f"Apple ID [{saved}]: "
            entered = input_fn(prompt).strip().lower()
            resolved_apple_id = entered or saved
        else:
            if recheck_only:
                return ProbeResult(
                    ok=False,
                    apple_id="",
                    session_dir=str(resolved_dir),
                    error="No Apple ID provided or saved for --recheck.",
                    hint="Run `chitra probe --apple-id you@example.com` first.",
                )
            resolved_apple_id = input_fn("Apple ID (email): ").strip().lower()

    if not resolved_apple_id:
        return ProbeResult(
            ok=False,
            apple_id="",
            session_dir=str(resolved_dir),
            error="Apple ID cannot be empty.",
        )

    result = ProbeResult(
        ok=False,
        apple_id=resolved_apple_id,
        session_dir=str(resolved_dir),
    )

    api: Any = None
    # Step 1: Try reusing an existing trusted session without prompting for a password.
    try:
        candidate = factory(
            resolved_apple_id,
            password=None,
            cookie_directory=str(resolved_dir),
            authenticate=False,
        )
        if reuse_cached_session(candidate):
            api = candidate
            result.reused_session = True
            result.trusted_session = True
    except PyiCloudConnectionException:
        result.error = "Could not reach iCloud."
        result.hint = "Check your network connection and try again."
        return result
    except Exception as exc:
        print(f"Cached session reuse skipped: {redact_text(str(exc))}", file=err_stream)

    # Step 2: If no valid cached session, either fail (--recheck) or run SRP login + 2FA.
    if api is None:
        if recheck_only:
            result.error = "No valid cached iCloud session found."
            result.hint = (
                "Your session expired or has not been created yet. Run `chitra probe` "
                "without --recheck to sign in and establish a trusted session."
            )
            return result

        password = password_fn(f"Password for {resolved_apple_id} (hidden): ")
        if not password:
            result.error = "Password cannot be empty."
            return result

        try:
            api = factory(
                resolved_apple_id,
                password=password,
                cookie_directory=str(resolved_dir),
            )
        except PyiCloudPCSTimeoutException as exc:
            result.adp_blocked = True
            result.error = redact_text(f"Advanced Data Protection (PCS) consent timed out: {exc}")
            result.hint = (
                "Your account has Advanced Data Protection enabled. On your iPhone/Mac, "
                "ensure Settings -> [Your Name] -> iCloud -> 'Access iCloud Data on the Web' "
                "is ON, and approve the web-access prompt when it appears."
            )
            return result
        except PyiCloudFailedLoginException as exc:
            result.error = redact_text(f"Apple ID sign-in failed: {exc}")
            result.hint = "Double-check your Apple ID (lowercase email) and password."
            return result
        except PyiCloudAccountLockedException as exc:
            result.error = redact_text(f"Apple account is locked or requires recovery: {exc}")
            return result
        except (PyiCloudSecurityKeyException, PyiCloudSecurityKeyTimeoutException) as exc:
            result.error = redact_text(f"Hardware security key authentication failed: {exc}")
            return result
        except PyiCloudConnectionException as exc:
            result.error = redact_text(f"Could not connect to Apple iCloud: {exc}")
            return result
        except PyiCloudException as exc:
            result.error = redact_text(f"iCloud authentication error: {exc}")
            return result
        except Exception as exc:
            result.error = redact_text(f"Unexpected iCloud authentication error: {exc}")
            return result

        # Handle 2FA / HSA2 verification interactively.
        if getattr(api, "requires_2fa", False):
            print("Two-factor authentication required. Check your trusted Apple device for a 6-digit code.", file=err_stream)
            code = input_fn("6-digit verification code: ").strip()
            try:
                if not api.validate_2fa_code(code):
                    result.error = "That code isn’t right. Try again."
                    return result
            except (
                PyiCloudTrustedDeviceVerificationException,
                PyiCloudTrustedDevicePromptException,
                PyiCloud2FARequiredException,
                PyiCloudAPIResponseException,
            ) as exc:
                result.error = redact_text(f"2FA verification failed: {exc}")
                return result
            except Exception as exc:
                result.error = redact_text(f"2FA verification error: {exc}")
                return result

            result.requires_2fa_completed = True
            if not getattr(api, "is_trusted_session", False):
                try:
                    if not api.trust_session():
                        result.error = "2FA succeeded, but trusting this session failed."
                        return result
                except Exception as exc:
                    result.error = redact_text(f"2FA succeeded, but trusting this session failed: {exc}")
                    return result
        elif getattr(api, "requires_2sa", False):
            try:
                devices = getattr(api, "trusted_devices", [])
                if not devices:
                    result.error = "Legacy 2SA required, but no trusted devices were returned."
                    return result
                device = devices[0]
                if not api.send_verification_code(device):
                    result.error = "Failed to send 2SA verification code."
                    return result
                code = input_fn("Verification code: ").strip()
                if not api.validate_verification_code(device, code):
                    result.error = "Failed to verify 2SA code."
                    return result
            except Exception as exc:
                result.error = redact_text(f"2SA verification failed: {exc}")
                return result
            result.requires_2fa_completed = True

        result.trusted_session = bool(getattr(api, "is_trusted_session", False))
        try:
            if save_apple_id_fn:
                save_apple_id_fn(resolved_apple_id)
            else:
                save_apple_id(resolved_apple_id, resolved_dir)
        except OSError as exc:
            print(f"Could not save the Apple ID: {redact_text(str(exc))}", file=err_stream)

    # Record account-level PCS / Advanced Data Protection flags if exposed.
    api_data = getattr(api, "data", None)
    if isinstance(api_data, dict):
        if "pcsEnabled" in api_data:
            result.pcs_enabled = bool(api_data["pcsEnabled"])
        if "pcsServiceIdentitiesIncluded" in api_data:
            result.pcs_service_identities_included = bool(api_data["pcsServiceIdentitiesIncluded"])

    # Step 3: Probe CloudKit Photos libraries (PrimarySync + any Shared Library zones).
    try:
        photos = api.photos
    except PyiCloudPCSTimeoutException as exc:
        result.adp_blocked = True
        result.error = redact_text(f"Advanced Data Protection blocked Photos web access: {exc}")
        result.hint = (
            "Enable 'Access iCloud Data on the Web' in iCloud settings on a trusted Apple device "
            "and approve the consent prompt."
        )
        return result
    except PyiCloudServiceNotActivatedException as exc:
        result.error = redact_text(f"iCloud Photos is not activated on this account: {exc}")
        return result
    except PyiCloudAuthRequiredException as exc:
        result.error = redact_text(f"Session lacks Photos authorization: {exc}")
        return result
    except Exception as exc:
        msg = str(exc)
        if "pcs" in msg.lower() or "web access" in msg.lower() or "advanced data protection" in msg.lower():
            result.adp_blocked = True
            result.hint = (
                "This looks like an Advanced Data Protection / Web Access restriction. "
                "Check Settings -> [Your Name] -> iCloud -> Access iCloud Data on the Web."
            )
        result.error = redact_text(f"Failed to access iCloud Photos service: {exc}")
        return result

    # Probe the primary root library directly first because PhotosService.libraries
    # silently swallows root errors whenever legacy shared streams exist.
    get_root = getattr(photos, "_get_root_library", None)
    if callable(get_root):
        try:
            get_root()
        except Exception as exc:
            result.root_error = redact_text(f"{type(exc).__name__}: {exc}")

    try:
        libraries = _discover_libraries(photos)
    except Exception as exc:
        result.error = redact_text(f"Failed to discover Photos libraries: {exc}")
        return result

    if not libraries:
        result.error = result.root_error or "Authenticated to iCloud, but no Photos libraries were discovered."
        return result

    for name, lib in libraries.items():
        result.libraries.append(_inspect_library(str(name), lib, sample_limit=sample_limit))

    cloudkit_libs = [lib for lib in result.libraries if lib.kind != "shared-streams"]
    result.ok = any(lib.error is None and lib.total_photos is not None for lib in cloudkit_libs)
    if not result.ok and not result.error:
        if result.root_error:
            result.error = f"PrimarySync library failed: {result.root_error}"
            if "indexing" in result.root_error.lower():
                result.hint = (
                    "Apple reported that iCloud Photos indexing is not FINISHED or unavailable "
                    "on this endpoint. Check icloud.com/photos in a browser to verify your library loads."
                )
        else:
            result.error = "No readable CloudKit Photos library found (only legacy shared streams were returned)."
    return result
