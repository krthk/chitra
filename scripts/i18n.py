#!/usr/bin/env python3
"""Check and inspect Chitra's i18n catalogs, QML literals, and desktop entry.

Standard library only. Used by developers, coding agents, and `tests/test_qa_i18n.py`.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]

# User-visible QML properties whose string literals must go through qsTr(...).
QML_TEXT_PROP_RE = re.compile(
    r"""(?<![\w.])(text|title|placeholderText|Accessible\.name|Accessible\.description|ToolTip\.text)\s*:\s*("(?:[^"\\]|\\.)*"|'(?:[^'\\]|\\.)*')"""
)
PLACEHOLDER_RE = re.compile(r"%L?(?:[1-9][0-9]?|n)")
ESCAPE_RE = re.compile(r"\\(?:u[0-9a-fA-F]{4}|x[0-9a-fA-F]{2}|.)")

# Intentional untranslated brand names and attribution literals in QML.
ALLOWED_QML_LITERALS = frozenset({
    "Chitra",
    "Natural Earth · GeoNames",
})


def _unescape_qml_literal(quoted: str) -> str:
    body = quoted[1:-1]

    def repl(match: re.Match[str]) -> str:
        seq = match.group(0)
        if seq.startswith("\\u"):
            return chr(int(seq[2:], 16))
        if seq.startswith("\\x"):
            return chr(int(seq[2:], 16))
        return {"\\n": "\n", "\\t": "\t", "\\r": "\r"}.get(seq, seq[1])

    return ESCAPE_RE.sub(repl, body)


def _needs_translation(value: str) -> bool:
    if not value or value in ALLOWED_QML_LITERALS:
        return False
    # Require at least two ASCII letters so single-key glyphs, punctuation,
    # Private Use Area icons (\ue000), numbers, and separators are ignored.
    return bool(re.search(r"[A-Za-z]{2,}", value))


def check_qml_literals(src_dir: Path) -> list[str]:
    problems: list[str] = []
    for path in sorted(src_dir.glob("*.qml")):
        in_block_comment = False
        for lineno, raw_line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            line = raw_line
            if in_block_comment:
                end = line.find("*/")
                if end < 0:
                    continue
                line = line[end + 2:]
                in_block_comment = False
            while "/*" in line:
                start = line.index("/*")
                end = line.find("*/", start + 2)
                if end < 0:
                    line = line[:start]
                    in_block_comment = True
                    break
                line = line[:start] + line[end + 2:]
            stripped = line.split("//", 1)[0]
            for match in QML_TEXT_PROP_RE.finditer(stripped):
                prop, literal = match.group(1), match.group(2)
                value = _unescape_qml_literal(literal)
                if _needs_translation(value):
                    problems.append(
                        f"{path.name}:{lineno}: untranslated QML literal for {prop}: {literal} (wrap in qsTr(...))"
                    )
    return problems


def placeholders(text: str) -> list[str]:
    return sorted(PLACEHOLDER_RE.findall(text))


def check_catalogs(i18n_dir: Path, desktop_file: Path | None = None) -> list[str]:
    problems: list[str] = []
    en_path = i18n_dir / "en.json"
    if not en_path.is_file():
        return [f"missing base catalog: {en_path}"]
    try:
        english = json.loads(en_path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        return [f"en.json: invalid JSON: {exc}"]
    if not isinstance(english, dict) or not english:
        return ["en.json: must be a non-empty JSON object"]

    desktop_text = desktop_file.read_text(encoding="utf-8") if desktop_file and desktop_file.is_file() else ""

    for path in sorted(i18n_dir.glob("*.json")):
        code = path.stem
        try:
            catalog = json.loads(path.read_text(encoding="utf-8"))
        except json.JSONDecodeError as exc:
            problems.append(f"{code}.json: invalid JSON: {exc}")
            continue
        if not isinstance(catalog, dict) or not catalog:
            problems.append(f"{code}.json: must be a non-empty JSON object")
            continue

        if desktop_file is not None and code != "en":
            desktop_code = code.replace("-", "_")
            if f"\nComment[{desktop_code}]=" not in ("\n" + desktop_text):
                problems.append(f"{desktop_file.name}: missing Comment[{desktop_code}]= for {code}")

        for key in english:
            if key not in catalog:
                problems.append(f"{code}.json: missing key: {key!r}")

        for key, value in catalog.items():
            if key not in english:
                problems.append(f"{code}.json: extra key not in en.json: {key!r}")
                continue
            source = english[key]
            if isinstance(source, str):
                if not isinstance(value, str) or not value.strip():
                    problems.append(f"{code}.json: {key!r}: must be a non-empty string")
                elif placeholders(value) != placeholders(key):
                    problems.append(f"{code}.json: {key!r}: placeholder mismatch ({placeholders(value)} != {placeholders(key)})")
            elif isinstance(source, dict):
                if not isinstance(value, dict) or "other" not in value:
                    problems.append(f"{code}.json: {key!r}: must be a plural object with 'other'")
                    continue
                wanted = placeholders(source.get("other", ""))
                for cat, form in value.items():
                    if not isinstance(form, str) or not form.strip():
                        problems.append(f"{code}.json: {key!r}: plural form {cat!r} must be a non-empty string")
                        continue
                    has = placeholders(form)
                    needed = list(wanted)
                    if cat != "other":
                        needed = [p for p in needed if not (p.endswith("n") and p not in has)]
                    if has != needed:
                        problems.append(f"{code}.json: {key!r}: plural form {cat!r} placeholder mismatch ({has} != {needed})")
    return problems


def check_repo(root: Path = ROOT) -> list[str]:
    problems = check_qml_literals(root / "src")
    problems += check_catalogs(root / "src/i18n", root / "share/chitra.desktop")
    return problems


def missing_by_language(i18n_dir: Path) -> dict[str, list[str]]:
    english = json.loads((i18n_dir / "en.json").read_text(encoding="utf-8"))
    out: dict[str, list[str]] = {}
    for path in sorted(i18n_dir.glob("*.json")):
        if path.stem == "en":
            continue
        catalog = json.loads(path.read_text(encoding="utf-8"))
        missing = [k for k in english if k not in catalog]
        if missing:
            out[path.stem] = missing
    return out


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("check", help="Validate QML literals, catalog completeness, placeholders, and desktop entry")
    sub.add_parser("missing", help="Print keys in en.json missing from other catalogs")
    args = parser.parse_args(argv)

    if args.cmd == "check":
        problems = check_repo(ROOT)
        for problem in problems:
            print(problem, file=sys.stderr)
        if not problems:
            catalogs = sorted(p.stem for p in (ROOT / "src/i18n").glob("*.json"))
            print(f"i18n OK ({len(catalogs)} catalogs: {', '.join(catalogs)})")
            return 0
        return 1

    missing = missing_by_language(ROOT / "src/i18n")
    if not missing:
        print("All catalogs are 100% complete.")
        return 0
    print(json.dumps(missing, indent=2, ensure_ascii=False))
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
