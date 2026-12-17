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
QML_TEXT_PROPS = frozenset({
    "text",
    "title",
    "placeholderText",
    "label",
    "Accessible.name",
    "Accessible.description",
    "ToolTip.text",
})
PLACEHOLDER_RE = re.compile(r"%L?(?:[1-9][0-9]?|n)")
ESCAPE_RE = re.compile(r"\\(?:u[0-9a-fA-F]{4}|x[0-9a-fA-F]{2}|.)")

# Intentional untranslated brand names and attribution literals in QML.
ALLOWED_QML_LITERALS = frozenset({
    "Chitra",
    "Natural Earth · GeoNames",
})

# Non-display helper/key functions whose string arguments are never user-facing UI text.
TRANSLATION_CALLS = frozenset({"qsTr", "qsTranslate", "QT_TR_NOOP", "tr"})
NON_UI_ARG_CALLS = frozenset({
    "toLocaleString",
    "toLocaleDateString",
    "toLocaleTimeString",
    "indexOf",
    "startsWith",
    "endsWith",
    "includes",
    "split",
    "match",
    "replace",
    "property",
    "setting",
})
COMPARISON_OPS = frozenset({"==", "===", "!=", "!=="})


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


# Pure keyboard shortcut annotations (e.g. " (Shift+R)", "Ctrl+V") are not prose.
SHORTCUT_LITERAL_RE = re.compile(
    r"^\s*\(?(?:(?:Ctrl|Shift|Alt|Super|Meta|Esc|Tab|Enter|Space|Del|Backspace|Home|End|PgUp|PgDn|[A-Z0-9,.?])"
    r"(?:\+(?:Ctrl|Shift|Alt|Super|Meta|Esc|Tab|Enter|Space|Del|Backspace|Home|End|PgUp|PgDn|[A-Z0-9,.?]))*)\)?\s*$"
)


def _needs_translation(value: str) -> bool:
    if not value or value in ALLOWED_QML_LITERALS or SHORTCUT_LITERAL_RE.match(value):
        return False
    # Require at least two ASCII letters so single-key glyphs, punctuation,
    # Private Use Area icons (\ue000), numbers, and separators are ignored.
    return bool(re.search(r"[A-Za-z]{2,}", value))


def _tokenize_qml(source: str) -> list[tuple[str, str, int]]:
    """Tokenize QML while stripping // and /* */ comments only outside quoted strings."""
    tokens: list[tuple[str, str, int]] = []
    n = len(source)
    i = 0
    line = 1
    while i < n:
        c = source[i]
        if c == "\n":
            tokens.append(("NL", "\n", line))
            line += 1
            i += 1
        elif c in " \t\r":
            i += 1
        elif c == "/" and i + 1 < n and source[i + 1] == "/":
            i += 2
            while i < n and source[i] != "\n":
                i += 1
        elif c == "/" and i + 1 < n and source[i + 1] == "*":
            i += 2
            while i + 1 < n and not (source[i] == "*" and source[i + 1] == "/"):
                if source[i] == "\n":
                    line += 1
                i += 1
            i = min(n, i + 2)
        elif c in ("'", '"'):
            start = i
            start_line = line
            quote = c
            i += 1
            while i < n and source[i] != quote:
                if source[i] == "\\" and i + 1 < n:
                    if source[i + 1] == "\n":
                        line += 1
                    i += 2
                else:
                    if source[i] == "\n":
                        line += 1
                    i += 1
            if i < n:
                i += 1
            tokens.append(("STR", source[start:i], start_line))
        elif c.isalpha() or c == "_":
            start = i
            while i < n and (source[i].isalnum() or source[i] in "_"):
                i += 1
            tokens.append(("IDENT", source[start:i], line))
        elif c.isdigit():
            start = i
            while i < n and (source[i].isalnum() or source[i] == "."):
                i += 1
            tokens.append(("NUM", source[start:i], line))
        else:
            for op in ("===", "!==", "==", "!=", "&&", "||", "<=", ">=", "=>"):
                if source.startswith(op, i):
                    tokens.append(("OP", op, line))
                    i += len(op)
                    break
            else:
                tokens.append(("PUNCT", c, line))
                i += 1
    return tokens


def _prev_sig(tokens: list[tuple[str, str, int]], idx: int) -> int:
    j = idx - 1
    while j >= 0 and tokens[j][0] == "NL":
        j -= 1
    return j


def _next_sig(tokens: list[tuple[str, str, int]], idx: int) -> int:
    j = idx + 1
    while j < len(tokens) and tokens[j][0] == "NL":
        j += 1
    return j


def _is_continuation_prev(tok: tuple[str, str, int]) -> bool:
    kind, val, _ = tok
    if kind == "OP":
        return True
    if kind == "PUNCT" and val in "?:+-*/%,.(":
        return True
    if kind == "IDENT" and val in ("return", "else", "typeof"):
        return True
    return False


def _is_continuation_next(tok: tuple[str, str, int]) -> bool:
    kind, val, _ = tok
    if kind == "OP":
        return True
    if kind == "PUNCT" and val in "?:+.,":
        return True
    return False


def _scan_binding(
    tokens: list[tuple[str, str, int]],
    start: int,
    prop_name: str,
    filename: str,
    problems: list[str],
) -> int:
    """Scan one QML binding expression starting after `prop:` and return the next index."""
    n = len(tokens)
    i = _next_sig(tokens, start - 1)
    if i >= n:
        return n

    # Determine the end of the binding expression.
    if tokens[i] == ("PUNCT", "{", tokens[i][2]):
        depth = 0
        j = i
        while j < n:
            if tokens[j][0] == "PUNCT" and tokens[j][1] == "{":
                depth += 1
            elif tokens[j][0] == "PUNCT" and tokens[j][1] == "}":
                depth -= 1
                if depth == 0:
                    j += 1
                    break
            j += 1
        end = j
    else:
        paren = 0
        bracket = 0
        brace = 0
        j = i
        while j < n:
            kind, val, _ = tokens[j]
            if kind == "PUNCT":
                if val == "(":
                    paren += 1
                elif val == ")":
                    if paren == 0:
                        break
                    paren -= 1
                elif val == "[":
                    bracket += 1
                elif val == "]":
                    if bracket == 0:
                        break
                    bracket -= 1
                elif val == "{":
                    brace += 1
                elif val == "}":
                    if brace == 0:
                        break
                    brace -= 1
                elif val in (";", ",") and paren == 0 and bracket == 0 and brace == 0:
                    break
            elif kind == "NL" and paren == 0 and bracket == 0 and brace == 0:
                prev_i = _prev_sig(tokens, j)
                next_i = _next_sig(tokens, j)
                if prev_i >= i and next_i < n and (
                    _is_continuation_prev(tokens[prev_i]) or _is_continuation_next(tokens[next_i])
                ):
                    j += 1
                    continue
                break
            j += 1
        end = j

    # Walk tokens in [i, end) and inspect string literals in value positions.
    call_stack: list[str] = []
    k = i
    while k < end:
        kind, val, lineno = tokens[k]
        if kind == "PUNCT" and val == "(":
            prev_k = _prev_sig(tokens, k)
            callee = tokens[prev_k][1] if prev_k >= i and tokens[prev_k][0] == "IDENT" else ""
            call_stack.append(callee)
        elif kind == "PUNCT" and val == ")" and call_stack:
            call_stack.pop()
        elif kind == "STR":
            in_ignored_call = any(c in TRANSLATION_CALLS or c in NON_UI_ARG_CALLS for c in call_stack)
            if not in_ignored_call:
                prev_k = _prev_sig(tokens, k)
                next_k = _next_sig(tokens, k)
                is_comparison = (
                    (prev_k >= i and tokens[prev_k][0] == "OP" and tokens[prev_k][1] in COMPARISON_OPS)
                    or (next_k < end and tokens[next_k][0] == "OP" and tokens[next_k][1] in COMPARISON_OPS)
                )
                is_subscript = prev_k >= i and tokens[prev_k][0] == "PUNCT" and tokens[prev_k][1] == "["
                is_object_key = (
                    next_k < end and tokens[next_k][0] == "PUNCT" and tokens[next_k][1] == ":"
                    and prev_k >= i and tokens[prev_k][0] == "PUNCT" and tokens[prev_k][1] in ("{", ",")
                )
                if not (is_comparison or is_subscript or is_object_key):
                    value = _unescape_qml_literal(val)
                    if _needs_translation(value):
                        problems.append(
                            f"{filename}:{lineno}: untranslated QML literal for {prop_name}: {val} (wrap in qsTr(...))"
                        )
        k += 1
    return end


def check_qml_literals(src_dir: Path) -> list[str]:
    problems: list[str] = []
    for path in sorted(src_dir.glob("*.qml")):
        tokens = _tokenize_qml(path.read_text(encoding="utf-8"))
        n = len(tokens)
        i = 0
        while i < n:
            if tokens[i][0] == "IDENT":
                # Match either `prop:` or `Qualifier.prop:` (e.g. `Accessible.name:`).
                prop_name = tokens[i][1]
                colon_idx = i + 1
                if (
                    i + 3 < n
                    and tokens[i + 1][0] == "PUNCT"
                    and tokens[i + 1][1] == "."
                    and tokens[i + 2][0] == "IDENT"
                ):
                    dotted = f"{tokens[i][1]}.{tokens[i + 2][1]}"
                    if dotted in QML_TEXT_PROPS:
                        prop_name = dotted
                        colon_idx = i + 3
                if (
                    prop_name in QML_TEXT_PROPS
                    and colon_idx < n
                    and tokens[colon_idx][0] == "PUNCT"
                    and tokens[colon_idx][1] == ":"
                ):
                    prev_i = _prev_sig(tokens, i)
                    # Skip `property string text: ...` declarations and ternary `:`.
                    is_decl = prev_i >= 0 and tokens[prev_i][0] == "IDENT" and tokens[prev_i][1] in ("string", "var", "alias")
                    is_member = prev_i >= 0 and tokens[prev_i][0] == "PUNCT" and tokens[prev_i][1] == "."
                    if not is_decl and not is_member:
                        i = _scan_binding(tokens, colon_idx + 1, prop_name, path.name, problems)
                        continue
            i += 1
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
