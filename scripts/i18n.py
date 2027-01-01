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
    "action",
    "help",
    "autoHint",
    "unit",
    "Accessible.name",
    "Accessible.description",
    "ToolTip.text",
})
# Properties that hold user-visible text only on specific QML components.
SCOPED_QML_TEXT_PROPS = {
    "InfoRow": frozenset({"value"}),
}
PLACEHOLDER_RE = re.compile(r"%L?(?:[1-9][0-9]?|n)")
ESCAPE_RE = re.compile(r"\\(?:u[0-9a-fA-F]{4}|x[0-9a-fA-F]{2}|.)")

# Intentional untranslated brand names and attribution literals in QML.
ALLOWED_QML_LITERALS = frozenset({
    "Chitra",
    "Natural Earth · GeoNames",
})

# The calls whose text check_sources() looks for in en.json.
TRANSLATION_CALLS = frozenset({"qsTr", "tr"})
# Non-display helper/key functions whose string arguments are never user-facing UI text.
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
    "property",
    "setting",
})
# Calls where only the first argument is non-display (e.g. search pattern), while later
# arguments (replacement text) are rendered verbatim.
FIRST_ARG_ONLY_NON_UI_CALLS = frozenset({"replace", "replaceAll"})
NON_VALUE_KEYWORDS = frozenset({
    "return",
    "typeof",
    "case",
    "in",
    "of",
    "else",
    "yield",
    "await",
    "throw",
    "new",
    "delete",
    "void",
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
    """Tokenize QML while stripping // and /* */ comments only outside strings/templates."""
    tokens: list[tuple[str, str, int]] = []
    n = len(source)
    i = 0
    line = 1
    tpl_brace_stack: list[int] = []

    def scan_template_chunk() -> None:
        nonlocal i, line
        chunk_start = i
        chunk_line = line
        while i < n:
            ch = source[i]
            if ch == "`":
                if i > chunk_start:
                    tokens.append(("TPL", "`" + source[chunk_start:i] + "`", chunk_line))
                i += 1
                return
            if ch == "$" and i + 1 < n and source[i + 1] == "{":
                if i > chunk_start:
                    tokens.append(("TPL", "`" + source[chunk_start:i] + "`", chunk_line))
                tokens.append(("PUNCT", "${", line))
                tpl_brace_stack.append(0)
                i += 2
                return
            if ch == "\\" and i + 1 < n:
                if source[i + 1] == "\n":
                    line += 1
                i += 2
            else:
                if ch == "\n":
                    line += 1
                i += 1
        if i > chunk_start:
            tokens.append(("TPL", "`" + source[chunk_start:i] + "`", chunk_line))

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
        elif c == "`":
            i += 1
            scan_template_chunk()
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
        elif c == "{" and tpl_brace_stack:
            tpl_brace_stack[-1] += 1
            tokens.append(("PUNCT", "{", line))
            i += 1
        elif c == "}" and tpl_brace_stack:
            if tpl_brace_stack[-1] > 0:
                tpl_brace_stack[-1] -= 1
                tokens.append(("PUNCT", "}", line))
                i += 1
            else:
                tpl_brace_stack.pop()
                tokens.append(("PUNCT", "}", line))
                i += 1
                scan_template_chunk()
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
            if tokens[j][0] == "PUNCT" and tokens[j][1] in ("{", "${"):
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
                elif val in ("{", "${"):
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

    # Walk tokens in [i, end) and inspect string/template literals in value positions.
    # call_stack entries: [callee_name, arg_index, bracket_depth_at_call, brace_depth_at_call]
    call_stack: list[list[object]] = []
    bracket_is_subscript: list[bool] = []
    brace_depth = 0
    k = i
    while k < end:
        kind, val, lineno = tokens[k]
        if kind == "PUNCT" and val == "(":
            prev_k = _prev_sig(tokens, k)
            callee = tokens[prev_k][1] if prev_k >= i and tokens[prev_k][0] == "IDENT" else ""
            call_stack.append([callee, 0, len(bracket_is_subscript), brace_depth])
        elif kind == "PUNCT" and val == ")" and call_stack:
            call_stack.pop()
        elif kind == "PUNCT" and val == "," and call_stack:
            top = call_stack[-1]
            if len(bracket_is_subscript) == top[2] and brace_depth == top[3]:
                top[1] = int(top[1]) + 1
        elif kind == "PUNCT" and val == "[":
            prev_k = _prev_sig(tokens, k)
            is_sub = prev_k >= i and (
                (tokens[prev_k][0] == "IDENT" and tokens[prev_k][1] not in NON_VALUE_KEYWORDS)
                or (tokens[prev_k][0] == "PUNCT" and tokens[prev_k][1] in (")", "]"))
            )
            bracket_is_subscript.append(is_sub)
        elif kind == "PUNCT" and val == "]" and bracket_is_subscript:
            bracket_is_subscript.pop()
        elif kind == "PUNCT" and val in ("{", "${"):
            brace_depth += 1
        elif kind == "PUNCT" and val == "}" and brace_depth > 0:
            brace_depth -= 1
        elif kind in ("STR", "TPL"):
            in_ignored_call = False
            for callee, arg_idx, _, _ in call_stack:
                if callee in TRANSLATION_CALLS or callee in NON_UI_ARG_CALLS:
                    in_ignored_call = True
                    break
                if callee in FIRST_ARG_ONLY_NON_UI_CALLS and arg_idx == 0:
                    in_ignored_call = True
                    break
            if not in_ignored_call:
                prev_k = _prev_sig(tokens, k)
                next_k = _next_sig(tokens, k)
                is_comparison = (
                    (prev_k >= i and tokens[prev_k][0] == "OP" and tokens[prev_k][1] in COMPARISON_OPS)
                    or (next_k < end and tokens[next_k][0] == "OP" and tokens[next_k][1] in COMPARISON_OPS)
                )
                is_subscript = bool(bracket_is_subscript and bracket_is_subscript[-1])
                is_object_key = (
                    kind == "STR"
                    and next_k < end and tokens[next_k][0] == "PUNCT" and tokens[next_k][1] == ":"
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
        type_stack: list[str] = []
        i = 0
        while i < n:
            if tokens[i][0] == "PUNCT" and tokens[i][1] in ("{", "${"):
                enclosing = ""
                if tokens[i][1] == "{":
                    prev_i = _prev_sig(tokens, i)
                    if prev_i >= 0 and tokens[prev_i][0] == "IDENT":
                        enclosing = tokens[prev_i][1]
                        # For `component InfoRow: RowLayout {`, associate the body with InfoRow.
                        p2 = _prev_sig(tokens, prev_i)
                        if p2 >= 0 and tokens[p2][0] == "PUNCT" and tokens[p2][1] == ":":
                            p3 = _prev_sig(tokens, p2)
                            p4 = _prev_sig(tokens, p3) if p3 >= 0 else -1
                            if (
                                p3 >= 0 and tokens[p3][0] == "IDENT"
                                and p4 >= 0 and tokens[p4][0] == "IDENT" and tokens[p4][1] == "component"
                            ):
                                enclosing = tokens[p3][1]
                type_stack.append(enclosing)
                i += 1
                continue
            if tokens[i][0] == "PUNCT" and tokens[i][1] == "}" and type_stack:
                type_stack.pop()
                i += 1
                continue
            if tokens[i][0] == "STR" and len(tokens[i][1]) >= 2:
                # A quoted object key (`{ "action": "..." }`) binds a displayed value like a bare key.
                key = tokens[i][1][1:-1]
                prev_i = _prev_sig(tokens, i)
                next_i = _next_sig(tokens, i)
                if (
                    key in QML_TEXT_PROPS
                    and prev_i >= 0 and tokens[prev_i][0] == "PUNCT" and tokens[prev_i][1] in ("{", ",")
                    and next_i < n and tokens[next_i][0] == "PUNCT" and tokens[next_i][1] == ":"
                ):
                    i = _scan_binding(tokens, next_i + 1, key, path.name, problems)
                    continue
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
                current_type = type_stack[-1] if type_stack else ""
                is_checked_prop = (
                    prop_name in QML_TEXT_PROPS
                    or prop_name in SCOPED_QML_TEXT_PROPS.get(current_type, ())
                )
                if (
                    is_checked_prop
                    and colon_idx < n
                    and tokens[colon_idx][0] == "PUNCT"
                    and tokens[colon_idx][1] == ":"
                ):
                    prev_i = _prev_sig(tokens, i)
                    # Skip `property alias` bindings and member accesses (`obj.text:`).
                    # Keep `property string label: "..."` defaults so hardcoded defaults are caught.
                    is_alias_decl = prev_i >= 0 and tokens[prev_i][0] == "IDENT" and tokens[prev_i][1] == "alias"
                    is_member = prev_i >= 0 and tokens[prev_i][0] == "PUNCT" and tokens[prev_i][1] == "."
                    if not is_alias_decl and not is_member:
                        i = _scan_binding(tokens, colon_idx + 1, prop_name, path.name, problems)
                        continue
            i += 1
    return problems


def placeholders(text: str) -> list[str]:
    return sorted(PLACEHOLDER_RE.findall(text))


def _load_catalog_json(path: Path) -> object:
    """Parse a JSON catalog while rejecting duplicate keys at any object level."""
    def reject_duplicates(pairs: list[tuple[str, object]]) -> dict[str, object]:
        out: dict[str, object] = {}
        for key, value in pairs:
            if key in out:
                raise ValueError(f"duplicate key: {key!r}")
            out[key] = value
        return out

    return json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=reject_duplicates)


def check_catalogs(i18n_dir: Path, desktop_file: Path | None = None) -> list[str]:
    problems: list[str] = []
    en_path = i18n_dir / "en.json"
    if not en_path.is_file():
        return [f"missing base catalog: {en_path}"]
    try:
        english = _load_catalog_json(en_path)
    except (json.JSONDecodeError, ValueError) as exc:
        return [f"en.json: invalid JSON: {exc}"]
    if not isinstance(english, dict) or not english:
        return ["en.json: must be a non-empty JSON object"]

    desktop_text = desktop_file.read_text(encoding="utf-8") if desktop_file and desktop_file.is_file() else ""

    for path in sorted(i18n_dir.glob("*.json")):
        code = path.stem
        try:
            catalog = _load_catalog_json(path)
        except (json.JSONDecodeError, ValueError) as exc:
            problems.append(f"{code}.json: invalid JSON: {exc}")
            continue
        if not isinstance(catalog, dict) or not catalog:
            problems.append(f"{code}.json: must be a non-empty JSON object")
            continue

        if list(catalog.keys()) != sorted(catalog.keys()):
            problems.append(f"{code}.json: keys are not sorted alphabetically (run `python3 scripts/i18n.py fmt`)")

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


# The house rules for text that a script can hold (AGENTS.md, "Text in the app").
HOUSE_RULES = (
    (re.compile("'"), "a straight apostrophe: write ’"),
    (re.compile(r"\bCould not\b|\bcannot\b", re.IGNORECASE), "“Could not”: write “Couldn’t”, “can’t”"),
    (re.compile(r"\b(sidecar|chitra-sync|catalog|cached|geotagged|2FA|2SA)\b", re.IGNORECASE), "a word for developers"),
    (re.compile(r"\blibrary updates?\b", re.IGNORECASE), "“library updates”: write “sync”"),
    (re.compile(r"\(s\)"), "“(s)”: use a plural form"),
)


def check_wording(i18n_dir: Path) -> list[str]:
    english = json.loads((i18n_dir / "en.json").read_text(encoding="utf-8"))
    return [f"en.json: {key!r}: {why}" for key in english for rule, why in HOUSE_RULES if rule.search(key)]


# What matters in C++, QML and JavaScript to find a translation call: comments and strings are skipped whole.
CODE_TOKEN_RE = re.compile(
    r'''(?P<skip>//[^\n]*|/\*.*?\*/|\bR"(?P<raw>[^\s()\\]*)\(.*?\)(?P=raw)"|\b\d[\w']*|\s+)'''
    r'''|(?P<text>"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*')|(?P<word>\w+)|(?P<mark>.)''',
    re.DOTALL,
)


def translated_sources(source: str) -> list[tuple[str | None, bool, int]]:
    """Every qsTr()/tr() call: its text (None when it isn't just a literal), whether it passes a count, and its line."""
    tokens = [(m.lastgroup, m.group(), m.start()) for m in CODE_TOKEN_RE.finditer(source) if m.lastgroup != "skip"]
    found: list[tuple[str | None, bool, int]] = []
    for i in range(len(tokens) - 1):
        if tokens[i][0] != "word" or tokens[i][1] not in TRANSLATION_CALLS or tokens[i + 1][1] != "(":
            continue
        line = source.count("\n", 0, tokens[i][2]) + 1
        j = i + 2
        parts: list[str] = []
        # The compiler joins literals that follow each other.
        while j < len(tokens) and tokens[j][0] == "text":
            parts.append(_unescape_qml_literal(tokens[j][1]))
            j += 1
        if j < len(tokens) and tokens[j][1] not in (",", ")"):
            parts = []  # an expression goes on after the literal: "Known" + label
        depth = commas = 0
        while j < len(tokens) and not (depth == 0 and tokens[j][1] in ")]}"):
            kind, value, _ = tokens[j]
            if kind == "mark":
                depth += (value in "([{") - (value in ")]}")
                commas += value == "," and depth == 0
            j += 1
        found.append(("".join(parts) if parts else None, commas >= 2, line))
    return found


def check_sources(src_dir: Path) -> list[str]:
    """Compare what the code translates with en.json, in both directions."""
    english = _load_catalog_json(src_dir / "i18n/en.json")
    problems: list[str] = []
    used: set[str] = set()
    for path in sorted(p for p in src_dir.iterdir() if p.suffix in (".qml", ".js", ".cpp", ".h")):
        for text, counted, line in translated_sources(path.read_text(encoding="utf-8")):
            where = f"{path.name}:{line}"
            if text is None:
                problems.append(f"{where}: qsTr()/tr() needs a literal, or the text can’t be found for translation")
                continue
            used.add(text)
            value = english.get(text)
            if value is None:
                problems.append(f"{where}: missing from en.json: {text!r}")
            elif counted and not (isinstance(value, dict) and set(value) == {"one", "other"} and value["other"] == text):
                problems.append(f"{where}: counted, so en.json needs its one and other forms: {text!r}")
            elif not counted and isinstance(value, dict):
                problems.append(f"{where}: has plural forms in en.json, but passes no count: {text!r}")
            elif not counted and value != text:
                problems.append(f"en.json: {text!r}: should be itself")
    problems += [f"en.json: no source translates it: {key!r}" for key in english if key not in used]
    return problems


def check_repo(root: Path = ROOT) -> list[str]:
    problems = check_qml_literals(root / "src")
    problems += check_catalogs(root / "src/i18n", root / "share/chitra.desktop")
    try:
        _load_catalog_json(root / "src/i18n/en.json")
    except (OSError, ValueError):
        return problems  # reported above, and what follows reads it
    problems += check_sources(root / "src")
    problems += check_wording(root / "src/i18n")
    return problems


def format_catalog(catalog: dict[str, object]) -> str:
    """Serialize a catalog with top-level keys sorted deterministically while preserving plural form order."""
    ordered = {key: catalog[key] for key in sorted(catalog)}
    return json.dumps(ordered, indent=2, ensure_ascii=False) + "\n"


def format_catalogs(i18n_dir: Path) -> list[Path]:
    """Validate all catalogs first, then rewrite any whose key order or formatting differs."""
    pending: list[tuple[Path, str]] = []
    for path in sorted(i18n_dir.glob("*.json")):
        raw = path.read_text(encoding="utf-8")
        try:
            catalog = _load_catalog_json(path)
        except (json.JSONDecodeError, ValueError) as exc:
            raise ValueError(f"{path.name}: invalid JSON: {exc}") from exc
        if not isinstance(catalog, dict) or not catalog:
            raise ValueError(f"{path.name}: must be a non-empty JSON object")
        formatted = format_catalog(catalog)
        if formatted != raw:
            pending.append((path, formatted))
    for path, formatted in pending:
        path.write_text(formatted, encoding="utf-8")
    return [path for path, _ in pending]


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
    sub.add_parser("check", help="Validate QML literals, the code's strings, catalog completeness, key order, placeholders, and desktop entry")
    sub.add_parser("fmt", help="Sort top-level keys alphabetically across all src/i18n/*.json catalogs")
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

    if args.cmd == "fmt":
        try:
            changed = format_catalogs(ROOT / "src/i18n")
        except ValueError as exc:
            print(exc, file=sys.stderr)
            return 1
        if changed:
            print(f"Formatted {len(changed)} catalogs: {', '.join(p.name for p in changed)}")
        else:
            print("All catalogs already formatted.")
        return 0

    missing = missing_by_language(ROOT / "src/i18n")
    if not missing:
        print("All catalogs are 100% complete.")
        return 0
    print(json.dumps(missing, indent=2, ensure_ascii=False))
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
