#!/usr/bin/env python3
"""Splits tests/chitra_tests.cpp and tests/qa_ui_tests.cpp into one class per domain (#526).

    python3 tools/split_tests/split_tests.py [--keep]

mapping.txt says which class each test goes to and which helpers are shared. Text moves
verbatim; only class boilerplate, includes and `inline` on shared helpers are written here.
Nothing is written unless the mapping places every piece of both files. The monoliths are
removed afterwards (--keep leaves them). Standard library only.
"""
from __future__ import annotations

import re
import sys
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cpp_items import Item, Line, SplitError, items_in, lines_of  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
MAPPING = Path(__file__).with_name("mapping.txt")
LIMIT = 4000  # lines per generated file
FIXTURE_SLOTS = ("initTestCase", "initTestCase_data", "init", "cleanup", "cleanupTestCase")


@dataclass
class Suite:
    name: str         # chitra_tests
    source: str       # the monolith, under tests/
    test_class: str
    prefix: str       # of the generated files
    support: str      # support file stem
    base: str
    title: str
    main_setup: str   # how main() creates the application object
    main_expected: str  # the monolith's entry point, so a change to it isn't lost


SUITES = [
    Suite("chitra_tests", "chitra_tests.cpp", "ChitraTests", "chitra_tests", "chitra_test_support",
          "ChitraTestBase", "Core tests",
          "    chitra::GuiApplication app(argc, argv);\n    app.setAttribute(Qt::AA_Use96Dpi, true);\n",
          "int main(int argc, char *argv[]) { chitra::GuiApplication app(argc, argv); "
          "app.setAttribute(Qt::AA_Use96Dpi, true); ChitraTests tc; QTEST_SET_MAIN_SOURCE_PATH "
          "return QTest::qExec(&tc, argc, argv); }"),
    Suite("chitra_ui_tests", "qa_ui_tests.cpp", "QaUiTests", "ui_tests", "ui_test_support",
          "UiTestBase", "Click-through UI tests",
          # What QTEST_MAIN does with Qt Gui and without Widgets.
          "    QGuiApplication app(argc, argv);\n    app.setAttribute(Qt::AA_Use96Dpi, true);\n",
          "QTEST_MAIN(QaUiTests)"),
]


@dataclass
class Mapping:
    base: list[str] = field(default_factory=list)
    header: list[str] = field(default_factory=list)
    source: list[str] = field(default_factory=list)
    classes: dict[str, tuple[str, list[str]]] = field(default_factory=dict)  # class -> (domain, names)


def read_mapping(path: Path) -> dict[str, Mapping]:
    suites: dict[str, Mapping] = {}
    suite = names = None
    for number, raw in enumerate(path.read_text().split("\n"), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if m := re.fullmatch(r"\[suite (\w+)\]", line):
            suite, names = suites.setdefault(m[1], Mapping()), None
        elif suite is not None and line in ("[base]", "[header]", "[source]"):
            names = getattr(suite, line[1:-1])
        elif suite is not None and (m := re.fullmatch(r"\[class (\w+) (\w+)\]", line)):
            if m[1] in suite.classes or m[2] in [d for d, _ in suite.classes.values()] + ["main"]:
                raise SplitError(f"{path.name}:{number}: class or domain listed twice")
            names = []
            suite.classes[m[1]] = (m[2], names)
        elif names is not None and re.fullmatch(r"\w+", line):
            names.append(line)
        else:
            raise SplitError(f"{path.name}:{number}: not a section or a name: {line}")
    return suites


@dataclass
class Piece:
    start: int
    body: int
    end: int
    name: str
    names: list[str]  # every name inside, for a conditional block


class Source:
    def __init__(self, path: Path, suite: Suite):
        self.suite = suite
        self.lines: list[Line] = lines_of(path.read_text())
        self.used = Counter()              # input line -> times placed or replaced
        self.prologue: list[tuple[int, int]] = []
        self.helpers: list[Piece] = []
        self.members: list[Piece] = []
        self.class_comment: tuple[int, int] = (0, 0)
        self.entry_seen = False
        self.walk(items_in(self.lines, 0, len(self.lines), 0), 0)
        for i, line in enumerate(self.lines):
            if line.text.strip() and self.used[i] != 1:
                raise SplitError(f"{suite.source}:{i + 1} accounted for {self.used[i]} times: {line.text}")

    def text(self, start: int, end: int) -> list[str]:
        return [line.text for line in self.lines[start:end]]

    def use(self, start: int, end: int) -> None:
        for i in range(start, end):
            self.used[i] += 1

    def fail(self, item: Item, message: str):
        raise SplitError(f"{self.suite.source}:{item.body + 1}: {message}")

    def name_of(self, item: Item) -> str:
        head = item.head.replace("__attribute__((noinline))", "")
        if m := re.match(r"(?:struct|class|namespace|enum(?: class)?|union)\s+(\w+)", head):
            return m[1]
        head = re.split(r"(?<![=!<>+*/-])=(?!=)", head)[0]
        if m := re.search(r"([\w:]+)\s*\(", head):
            return m[1].split("::")[-1]
        words = re.findall(r"[A-Za-z_]\w*", head)
        if not words:
            self.fail(item, "cannot tell what this declares")
        return words[-1]

    def open_brace(self, item: Item, depth: int) -> int:
        """The line that opens the block a namespace or class item is."""
        line = next(k for k in range(item.body, item.end) if self.lines[k].after > depth)
        opening = self.lines[line].code.strip()
        if not opening.endswith("{") or self.lines[item.end - 1].code.strip() not in ("}", "};"):
            self.fail(item, "expected the braces of this block on lines of their own")
        return line

    def walk(self, items: list[Item], depth: int) -> None:
        for item in items:
            text = self.text(item.body, item.end)
            if item.kind == "trailing":
                if any(t.strip() for t in text):
                    if not self.helpers:
                        self.fail(item, "text that belongs to nothing")
                    self.helpers[-1].end = item.end
                    self.use(item.start, item.end)
            elif item.kind == "directive" and item.head.startswith("#include") and item.head.endswith('.moc"'):
                self.use(item.start, item.end)
            elif item.kind == "directive" and item.head.startswith("#include") \
                    or item.kind == "conditional" and all(
                        re.match(r"\s*(#.*)?$", t) for t in text):
                self.prologue.append((item.start, item.end))
                self.use(item.start, item.end)
            elif item.kind == "directive":
                self.fail(item, f"unexpected preprocessor line: {item.head}")
            elif item.kind == "conditional":
                inner = [i for i in items_in(self.lines, item.body + 1, item.end - 1, depth) if i.kind == "code"]
                if not inner:
                    self.fail(item, "conditional block without a declaration")
                names = [self.name_of(i) for i in inner]
                self.helpers.append(Piece(item.start, item.body, item.end, names[0], names))
                self.use(item.start, item.end)
            elif item.head == "namespace":
                opening = self.open_brace(item, depth)
                if any(t.strip() for t in self.text(item.start, item.body)):
                    self.prologue.append((item.start, item.body))
                    self.use(item.start, item.body)
                self.use(item.body, opening + 1)
                self.use(item.end - 1, item.end)
                self.walk(items_in(self.lines, opening + 1, item.end - 1, depth + 1), depth + 1)
            elif re.match(rf"class {self.suite.test_class}\b", item.head):
                opening = self.open_brace(item, depth)
                self.class_comment = (item.start, item.body)
                self.use(item.start, opening + 1)
                self.use(item.end - 1, item.end)
                self.walk_class(items_in(self.lines, opening + 1, item.end - 1, depth + 1))
            elif re.match(r"int main\b|QTEST_MAIN", item.head):
                entry = " ".join(" ".join(text).split())
                if entry != self.suite.main_expected:
                    self.fail(item, "the entry point changed: update Suite.main_setup and main_expected "
                                    "in split_tests.py to match")
                self.entry_seen = True
                self.use(item.start, item.end)
            else:
                name = self.name_of(item)
                self.helpers.append(Piece(item.start, item.body, item.end, name, [name]))
                self.use(item.start, item.end)

    def walk_class(self, items: list[Item]) -> None:
        for item in items:
            if item.kind == "access":
                if item.head != "private slots:":
                    self.fail(item, f"only `private slots:` is handled, not `{item.head}`")
                self.use(item.body, item.end)
                if any(t.strip() for t in self.text(item.start, item.body)):
                    self.fail(item, "comment above an access specifier would be lost")
            elif item.kind == "trailing":
                if any(t.strip() for t in self.text(item.body, item.end)):
                    self.members[-1].end = item.end
                    self.use(item.start, item.end)
            elif item.head == "Q_OBJECT":
                self.use(item.start, item.end)
            elif item.kind == "conditional":
                inner = [i for i in items_in(self.lines, item.body + 1, item.end - 1, 1) if i.kind == "code"]
                names = [self.name_of(i) for i in inner]
                if not names:
                    self.fail(item, "conditional block without a member")
                self.members.append(Piece(item.start, item.body, item.end, names[0], names))
                self.use(item.start, item.end)
            elif item.kind == "code":
                name = self.name_of(item)
                self.members.append(Piece(item.start, item.body, item.end, name, [name]))
                self.use(item.start, item.end)
            else:
                self.fail(item, f"unexpected line in the test class: {item.head}")

    def code(self, piece: Piece) -> str:
        return "\n".join(line.code for line in self.lines[piece.body:piece.end])


def place(source: Source, mapping: Mapping) -> tuple[dict[str, str], list[str]]:
    """{member name: class or "base"}, and every way the mapping and the file disagree."""
    problems: list[str] = []
    owner: dict[str, str] = {}
    listed = [("base", n) for n in mapping.base] + \
             [(c, n) for c, (_, names) in mapping.classes.items() for n in names]
    for cls, name in listed:
        if name in owner:
            problems.append(f"listed twice: {name}")
        owner[name] = cls
    helpers = mapping.header + mapping.source
    problems += [f"listed twice: {n}" for n, count in Counter(helpers).items() if count > 1]

    present = {n for piece in source.members for n in piece.names}
    for piece in source.members:
        classes = set()
        for name in piece.names:
            base = name[:-5] if name.endswith("_data") and name not in FIXTURE_SLOTS else None
            if base:
                if base not in present:
                    problems.append(f"{name} has no test function {base}")
                if name in owner:
                    problems.append(f"{name} goes with {base}: remove it from the mapping")
                name = base
            if name not in owner:
                if not base:
                    problems.append(f"test function or member not in any [class]: {name}")
                continue
            classes.add(owner[name])
        if len(classes) > 1:
            problems.append(f"one conditional block, several classes: {', '.join(piece.names)}")
    top = {n for piece in source.helpers for n in piece.names}
    for piece in source.helpers:
        if piece.name not in helpers:
            problems.append(f"top-level block not in [header] or [source]: {piece.name} "
                            f"(line {piece.body + 1})")
    problems += [f"no such test function or member: {n}" for n in owner if n not in present]
    problems += [f"no such top-level block: {n}" for n in helpers if n not in top]
    for name, cls in list(owner.items()):
        owner.setdefault(name + "_data", cls)
    return owner, list(dict.fromkeys(problems))


def hoisted(source: Source, owner: dict[str, str]) -> set[str]:
    """Helpers and data providers another class calls: they move to the base class."""
    by_name = {piece.name: piece for piece in source.members}
    tests = {n for n in by_name if not n.endswith("_data") and re.search(rf"\bvoid\s+{n}\s*\(\s*\)",
             source.code(by_name[n])) and not re.match(r"\s*static\b", source.code(by_name[n]))}
    out: set[str] = set()
    pending = [(owner[p.name], p) for p in source.members]
    while pending:
        cls, piece = pending.pop()
        for name in set(re.findall(r"\b(\w+)\b", source.code(piece))):
            if name == piece.name or name not in by_name or name in out or owner[name] in (cls, "base"):
                continue
            if name in tests and name not in FIXTURE_SLOTS:
                raise SplitError(f"{piece.name} calls the test {name}, which is in another class: "
                                 "map both to the same class")
            out.add(name)
            pending.append(("base", by_name[name]))
    return out


def inline(source: Source, piece: Piece) -> list[str]:
    """A shared helper as it can stand in a header many files include."""
    out = source.text(piece.start, piece.end)
    conditional = piece.name != "" and source.lines[piece.body].directive != ""
    items = items_in(source.lines, piece.body + 1, piece.end - 1, source.lines[piece.body].before) \
        if conditional else items_in(source.lines, piece.start, piece.end, source.lines[piece.start].before)
    for item in items:
        if item.kind != "code":
            continue
        if re.match(r"(struct|class|namespace|enum|union|extern|using|typedef)\b", item.head):
            continue
        code = "\n".join(l.code for l in source.lines[item.body:item.end]).rstrip()
        if not code.endswith("}") and not re.match(r"(static )?(const|constexpr)\b", item.head):
            source.fail(item, "don't know how to share this declaration")
        line = item.body - piece.start
        if re.match(r"\s*template\b", out[line]):
            source.fail(item, "templates need no `inline`: add the case to split_tests.py")
        if not re.match(r"\s*inline\b", out[line]):
            out[line] = re.sub(r"^static ", "", out[line])
            out[line] = "inline " + out[line]
    return out


def declaration(source: Source, piece: Piece) -> list[str]:
    """The header line for a definition that stays in the .cpp, if anything calls it."""
    code = source.code(piece).rstrip()
    if not code.endswith("}"):
        return []  # a variable initialised for its side effect
    head = "\n".join(source.text(piece.body, piece.end)).split("{", 1)[0].rstrip()
    if "=" in head:
        raise SplitError(f"{piece.name}: a [source] function with default arguments is not handled")
    return (head + ";").split("\n")


def join(chunks: list[str]) -> str:
    text = "\n".join(chunks).rstrip("\n")
    return re.sub(r"\n{3,}(?=#include \"\w+\.moc\"$)", "\n\n", text) + "\n"


def generate(source: Source, mapping: Mapping) -> dict[str, str]:
    suite = source.suite
    owner, problems = place(source, mapping)
    if problems:
        raise SplitError(f"mapping.txt does not match {suite.source}:\n  " + "\n  ".join(problems))
    if not source.entry_seen:
        raise SplitError(f"{suite.source}: no entry point found")
    shared = hoisted(source, owner)
    files: dict[str, str] = {}

    prologue = [t for start, end in source.prologue for t in source.text(start, end)]
    header = ["#pragma once", f"// {suite.title}: what every {suite.prefix}_<domain>.cpp shares.",
              *prologue, '#include "test_runner.h"', "", "namespace chitra_test {", ""]
    cpp = [f"// {suite.title}: shared definitions that must exist once in the executable.",
           f'#include "{suite.support}.h"', "", "namespace chitra_test {"]
    for piece in source.helpers:
        if piece.name in mapping.source:
            cpp += source.text(piece.start, piece.end)
            if decl := declaration(source, piece):
                header += ["", *decl]
        else:
            header += inline(source, piece)
    header += ["", "} // namespace chitra_test", "", "using namespace chitra_test;", ""]
    header += source.text(*source.class_comment)
    header += [f"// What every class of the suite inherits, so each is set up the same way.",
               f"class {suite.base} : public QObject {{", "    Q_OBJECT"]
    sections: dict[str, list[str]] = {}
    for piece in source.members:
        if owner[piece.name] != "base" and piece.name not in shared:
            continue
        if piece.name in FIXTURE_SLOTS:
            access = "private slots:"
        elif piece.name.endswith("_data"):
            access = "protected slots:"  # inherited: Qt Test finds a test's data by name
        else:
            access = "protected:"
        sections.setdefault(access, []).extend(source.text(piece.start, piece.end))
    for access in ("protected:", "protected slots:", "private slots:"):
        if access in sections:
            header += ["", access, *trim(sections[access])]
    header += ["};"]
    files[f"{suite.support}.h"] = join(header)
    if mapping.source:
        files[f"{suite.support}.cpp"] = join(cpp + ["", "} // namespace chitra_test"])

    for cls, (domain, _) in mapping.classes.items():
        body: list[str] = []
        for piece in source.members:
            if owner[piece.name] == cls and piece.name not in shared:
                body += source.text(piece.start, piece.end)
        stem = f"{suite.prefix}_{domain}"
        files[f"{stem}.cpp"] = join([
            f"// {suite.title}: {domain}. Run with `{suite.name} {cls} [testFunction...]`.",
            f'#include "{suite.support}.h"', "",
            f"class {cls} : public {suite.base} {{", "    Q_OBJECT", "", "private slots:",
            *trim(body), "};", "", f"CHITRA_TEST_CLASS({cls})", "",
            f'#include "{stem}.moc"'])

    files[f"{suite.prefix}_main.cpp"] = (
        f"// {suite.title}: the {suite.name} executable. Every class registers itself (test_runner.h).\n"
        f'#include "{suite.support}.h"\n\n'
        "int main(int argc, char *argv[]) {\n"
        f"{suite.main_setup}"
        "    QTEST_SET_MAIN_SOURCE_PATH\n"
        "    return chitra_test_runner::run(argc, argv);\n"
        "}\n")

    check_nothing_lost(source, files)
    print(f"{suite.name}:")
    for cls, (domain, _) in mapping.classes.items():
        tests = [p.name for p in source.members
                 if owner[p.name] == cls and p.name not in shared and not p.name.endswith("_data")]
        print(f"  {cls:18} {len(tests):4} functions")
    if shared:
        print(f"  moved to {suite.base}: {', '.join(sorted(shared))}")
    for name, text in files.items():
        count = text.count("\n")
        print(f"  tests/{name:28} {count:6} lines" + (f"  OVER {LIMIT}" if count > LIMIT else ""))
    return files


def trim(lines: list[str]) -> list[str]:
    while lines and not lines[0].strip():
        lines = lines[1:]
    while lines and not lines[-1].strip():
        lines = lines[:-1]
    return lines


def check_nothing_lost(source: Source, files: dict[str, str]) -> None:
    """Every non-blank line of each helper and member is in the output exactly as often as
    in the input, but for the `inline` a shared helper gains."""
    def normal(line: str) -> str:
        return re.sub(r"^(\s*)(inline |static )", r"\1", line)

    have = Counter(normal(l) for text in files.values() for l in text.split("\n") if l.strip())
    want = Counter(normal(l) for piece in source.helpers + source.members
                   for l in source.text(piece.start, piece.end) if l.strip())
    missing = want - have
    if missing:
        raise SplitError(f"{source.suite.source}: lost in the output: {next(iter(missing))!r}")


def main(argv: list[str]) -> int:
    tests = ROOT / "tests"
    try:
        mappings = read_mapping(MAPPING)
        files: dict[str, str] = {}
        problems = []
        for suite in SUITES:
            try:
                files.update(generate(Source(tests / suite.source, suite), mappings[suite.name]))
            except SplitError as error:
                problems.append(str(error))
        if problems:
            raise SplitError("\n".join(problems))
    except (SplitError, OSError) as error:
        print(f"split_tests: nothing written.\n{error}", file=sys.stderr)
        return 1
    for name, text in files.items():
        (tests / name).write_text(text)
    if "--keep" not in argv:
        for suite in SUITES:
            (tests / suite.source).unlink()
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
