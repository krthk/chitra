"""Splits C++ source into whole-line items at one brace depth, without parsing C++.

Only what finding item boundaries needs: comments, string, raw string and character
literals are blanked before braces are counted, and each branch of a preprocessor
conditional starts from the depth its #if was at. Standard library only.
"""
from __future__ import annotations

import re
from dataclasses import dataclass

RAW = re.compile(r'(?:u8|[uUL])?R"([^ ()\\\t\n]{0,16})\(')


class SplitError(Exception):
    pass


def mask(text: str) -> str:
    """text with comments and the contents of literals replaced by spaces; same length, same lines."""
    out = list(text)

    def blank(a: int, b: int) -> None:
        for k in range(a, b):
            if out[k] != "\n":
                out[k] = " "

    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith("//", i):
            end = text.find("\n", i)
            while end != -1 and text[end - 1] == "\\":
                end = text.find("\n", end + 1)
            end = n if end == -1 else end
            blank(i, end)
            i = end
        elif text.startswith("/*", i):
            end = text.find("*/", i + 2)
            if end == -1:
                raise SplitError("unterminated comment")
            blank(i, end + 2)
            i = end + 2
        elif c.isalnum() or c == "_":
            raw = RAW.match(text, i)
            if raw:
                close = ")" + raw.group(1) + '"'
                end = text.find(close, raw.end())
                if end == -1:
                    raise SplitError("unterminated raw string")
                blank(raw.end(), end)
                i = end + len(close)
                continue
            # An identifier or number; a ' inside a number is a digit separator.
            j = i + 1
            while j < n and (text[j].isalnum() or text[j] == "_"
                             or (text[j] == "'" and c.isdigit() and j + 1 < n and text[j + 1].isalnum())):
                j += 1
            # u8"..", L'..': leave the prefix, the next round reads the literal.
            i = j
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c:
                if text[j] == "\n":
                    raise SplitError(f"unterminated literal on line {text.count(chr(10), 0, i) + 1}")
                j += 2 if text[j] == "\\" else 1
            blank(i + 1, j)
            i = j + 1
        else:
            i += 1
    return "".join(out)


@dataclass
class Line:
    text: str
    code: str          # masked; empty for preprocessor lines
    directive: str     # "if", "else", "endif", "include", ... or ""
    before: int = 0    # brace depth at the start of the line
    after: int = 0
    low: int = 0       # lowest depth reached on the line


def lines_of(text: str) -> list[Line]:
    raw, masked = text.split("\n"), mask(text).split("\n")
    if raw and raw[-1] == "":
        raw.pop()
        masked.pop()
    lines: list[Line] = []
    depth = 0
    stack: list[list] = []  # [depth at #if, depth at the end of the first branch]
    continuation = False
    for number, (t, m) in enumerate(zip(raw, masked), 1):
        stripped = m.lstrip()
        if continuation or stripped.startswith("#"):
            directive = "" if continuation else re.match(r"#\s*(\w*)", stripped).group(1)
            continuation = t.endswith("\\")
            line = Line(t, "", directive or "continued", depth, depth, depth)
            if directive in ("if", "ifdef", "ifndef"):
                stack.append([depth, None])
            elif directive in ("else", "elif", "elifdef", "elifndef", "endif"):
                if not stack:
                    raise SplitError(f"line {number}: #{directive} without #if")
                start, first = stack[-1]
                if first is None:
                    stack[-1][1] = first = depth
                elif depth != first:
                    raise SplitError(f"line {number}: conditional branches leave different brace depths")
                if directive == "endif":
                    stack.pop()
                    depth = first
                else:
                    depth = start
                line.after = depth
            lines.append(line)
            continue
        before, low = depth, depth
        for c in m:
            if c == "{":
                depth += 1
            elif c == "}":
                depth -= 1
                low = min(low, depth)
        lines.append(Line(t, m, "", before, depth, low))
    if depth != 0 or stack:
        raise SplitError(f"unbalanced file: depth {depth}, {len(stack)} open conditionals")
    return lines


@dataclass
class Item:
    start: int         # first line (0-based), comments and blank lines above included
    body: int          # first line of code or directive
    end: int           # one past the last line
    head: str = ""     # masked code up to the first { or ;
    kind: str = ""     # "code", "directive", "access", "trailing" or "conditional"


def head_of(code: str) -> tuple[str, int]:
    """The masked code before the first { or ; outside parentheses, and that position."""
    parens = 0
    for position, c in enumerate(code):
        parens += (c == "(") - (c == ")")
        if parens == 0 and c in "{;":
            return code[:position], position
    return code, len(code)


def outside_parens(code: str) -> str:
    parens, out = 0, []
    for c in code:
        parens -= c == ")"
        if parens == 0:
            out.append(c)
        parens += c == "("
    return "".join(out)


def is_body_closed(head: str) -> bool:
    """Whether a closing brace ends a declaration with this head: a function, namespace
    or linkage block, not a class or an initialiser, which run on to their ;."""
    if re.match(r"\s*(template\s*<[^{]*>\s*)?(typedef\s+)?(class|struct|enum|union)\b", head):
        return False
    if re.search(r"(?<![=!<>+*/-])=(?!=)", outside_parens(re.sub(r"\boperator\s*[=!<>+*/-]+", "", head))):
        return False
    return bool(re.search(r"\)|\bnamespace\b|\bextern\b", head))


def items_in(lines: list[Line], first: int, last: int, depth: int) -> list[Item]:
    """The items of lines[first:last], whose braces start and end at `depth`. A conditional
    block around whole items is one item of kind "conditional"."""
    items: list[Item] = []
    start = first
    i = first
    while i < last:
        line = lines[i]
        if line.directive:
            if line.directive in ("if", "ifdef", "ifndef"):
                level, j = 0, i
                while True:
                    d = lines[j].directive
                    level += d in ("if", "ifdef", "ifndef")
                    level -= d == "endif"
                    if level == 0:
                        break
                    j += 1
                items.append(Item(start, i, j + 1, line.text.strip(), "conditional"))
                i = start = j + 1
                continue
            j = i + 1
            while j < last and lines[j].directive == "continued":
                j += 1
            items.append(Item(start, i, j, line.text.strip(), "directive"))
            i = start = j
            continue
        code = line.code.strip()
        if not code:
            i += 1
            continue
        if re.fullmatch(r"(public|private|protected|signals|public slots|private slots|private Q_SLOTS)\s*:", code):
            items.append(Item(start, i, i + 1, code, "access"))
            i = start = i + 1
            continue
        # A declaration or definition: runs until a ; or a closing } back at `depth`.
        body = i
        text = ""
        j = i
        while True:
            if j >= last:
                raise SplitError(f"line {body + 1}: item does not end")
            cur = lines[j]
            text += cur.code + "\n"
            stripped = text.rstrip()
            if cur.after == depth and stripped and not cur.directive:
                parens = text.count("(") - text.count(")")
                if parens == 0 and stripped.endswith(";"):
                    break
                if parens == 0 and stripped.endswith("}") and is_body_closed(head_of(text)[0]):
                    k = j + 1
                    while k < last and not lines[k].code.strip() and not lines[k].directive:
                        k += 1
                    if k >= last or not lines[k].code.lstrip().startswith(("{", ",")):
                        break
                if parens == 0 and re.fullmatch(r"\s*(Q_\w+|QTEST_\w+)(\(.*\))?", stripped, re.S):
                    break
            j += 1
        head = head_of(text)[0]
        items.append(Item(start, body, j + 1, " ".join(head.split()), "code"))
        i = start = j + 1
    if start < last:
        items.append(Item(start, start, last, "", "trailing"))
    for item in items:
        span = lines[item.start:item.end]
        if span and (span[0].before != depth or span[-1].after != depth or any(l.low < depth for l in span)):
            raise SplitError(f"lines {item.start + 1}-{item.end}: piece is not brace balanced")
    return items
