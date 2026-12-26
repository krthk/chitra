"""Chitra iCloud Photos sync sidecar."""

globals().pop("__version__", None)  # importlib.reload() looks it up again


def __getattr__(name: str) -> str:
    """``__version__``, looked up when first asked for: importlib.metadata takes longer to import
    than everything `chitra-sync start` does, which runs before each cold start of the app (#661)."""
    if name != "__version__":
        raise AttributeError(f"module {__name__!r} has no attribute {name!r}")
    from importlib.metadata import PackageNotFoundError, version

    try:
        found = version("chitra-sync")
    except PackageNotFoundError:
        found = "unknown"  # run from source without `uv sync`; a number here goes stale
    globals()["__version__"] = found
    return found
