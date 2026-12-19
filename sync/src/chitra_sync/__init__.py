"""Chitra iCloud Photos sync sidecar."""

from importlib.metadata import PackageNotFoundError, version

try:
    __version__ = version("chitra-sync")
except PackageNotFoundError:
    __version__ = "unknown"  # run from source without `uv sync`; a number here goes stale
