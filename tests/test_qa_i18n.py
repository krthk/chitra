"""Tests for scripts/i18n.py and repository i18n hygiene."""
from __future__ import annotations

import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import i18n  # noqa: E402


class I18nChecksTest(unittest.TestCase):
    def test_repo_passes_i18n_checks(self) -> None:
        problems = i18n.check_repo(ROOT)
        self.assertEqual(problems, [], "\n".join(problems))

    def test_qml_lint_catches_unwrapped_literal_and_allows_qstr_and_glyphs(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp)
            (src / "Sample.qml").write_text(
                "\n".join([
                    'import QtQuick',
                    'Item {',
                    '    Text { text: qsTr("Export") }',
                    '    Text { text: "Chitra" }',
                    '    Text { text: "\\ue000" }',
                    '    Text { text: mode === "offline" ? qsTr("Offline") : qsTr("Online") }',
                    '    Text { text: "Hardcoded button" }',
                    '    // Text { text: "Ignored comment" }',
                    '    Button { Accessible.name: "Missing qsTr" }',
                    '}',
                ]),
                encoding="utf-8",
            )
            problems = i18n.check_qml_literals(src)
            self.assertEqual(len(problems), 2, problems)
            self.assertIn("Hardcoded button", problems[0])
            self.assertIn("Missing qsTr", problems[1])

    def test_qml_lint_catches_ternary_multiline_block_label_and_comment_markers_in_strings(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp)
            (src / "EdgeCases.qml").write_text(
                "\n".join([
                    'import QtQuick',
                    'Item {',
                    '    Text { text: enabled ? "Export now" : "Cancel now" }',
                    '    Text {',
                    '        text:',
                    '            "Next line literal"',
                    '    }',
                    '    Text {',
                    '        text: {',
                    '            if (state === "ready") return "Block literal"',
                    '            return qsTr("OK")',
                    '        }',
                    '    }',
                    '    SidebarViewRow { label: "New filter" }',
                    '    Text { text: "Visit https://example.invalid for help" }',
                    '    Text { text: "Contains /* marker" }',
                    '    Text { text: "After slash star marker" }',
                    '}',
                ]),
                encoding="utf-8",
            )
            problems = i18n.check_qml_literals(src)
            joined = "\n".join(problems)
            for expected in (
                "Export now",
                "Cancel now",
                "Next line literal",
                "Block literal",
                "New filter",
                "Visit https://example.invalid for help",
                "Contains /* marker",
                "After slash star marker",
            ):
                self.assertIn(expected, joined, f"missed {expected!r} in:\n{joined}")
            self.assertEqual(len(problems), 8, problems)

    def test_qml_lint_catches_extra_props_templates_replace_arrays_defaults_and_qstranslate(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp)
            (src / "StrictCases.qml").write_text(
                "\n".join([
                    'import QtQuick',
                    'Item {',
                    '    property string label: "Default label literal"',
                    '    property string title: ""',
                    '    property string text: qsTr("Translated default")',
                    '    property alias placeholderText: inner.placeholderText',
                    '    property var shortcuts: [{ keys: "R", action: "Hardcoded shortcut" }]',
                    '    property var prefs: ({ help: "Hardcoded help", autoHint: "Hardcoded auto", unit: "MiB" })',
                    '    property var quoted: [{ "action": "Quoted key shortcut", \'help\': "Single quoted help" }]',
                    '    property var pick: enabled ? "label" : "Ternary not a key"',
                    '    InfoRow { label: qsTr("Status"); value: "Hardcoded info" }',
                    '    Slider { value: "Not an InfoRow" }',
                    '    Text { text: qsTranslate("Menu", "Unsupported translate") }',
                    '    Text { text: `Template literal text` }',
                    '    Text { text: `${enabled ? "Template branch" : qsTr("OK")}` }',
                    '    Text { text: `${qsTr("Clean template")}` }',
                    '    Text { text: qsTr("State: %1").replace("%1", "Hardcoded replacement") }',
                    '    Text { text: qsTr("State: %1").replace("%1", qsTr("Done")) }',
                    '    Text { text: ["Array element text"][0] }',
                    '    Text { text: labels["Subscript key"] }',
                    '}',
                ]),
                encoding="utf-8",
            )
            problems = i18n.check_qml_literals(src)
            joined = "\n".join(problems)
            for expected in (
                "Default label literal",
                "Hardcoded shortcut",
                "Hardcoded help",
                "Hardcoded auto",
                "MiB",
                "Hardcoded info",
                "Menu",
                "Unsupported translate",
                "Template literal text",
                "Template branch",
                "Hardcoded replacement",
                "Array element text",
                "Quoted key shortcut",
                "Single quoted help",
            ):
                self.assertIn(expected, joined, f"missed {expected!r} in:\n{joined}")
            for allowed in ("Ternary not a key", "Not an InfoRow", "Translated default", "Clean template", "Done", "Subscript key"):
                self.assertNotIn(allowed, joined, f"false positive for {allowed!r} in:\n{joined}")
            self.assertEqual(len(problems), 14, problems)

    def test_catalog_check_catches_missing_key_placeholder_and_desktop_comment(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            i18n_dir = root / "i18n"
            i18n_dir.mkdir()
            (i18n_dir / "en.json").write_text(json.dumps({
                "Export %1": "Export %1",
                "Save": "Save",
            }), encoding="utf-8")
            (i18n_dir / "pt-BR.json").write_text(json.dumps({
                "Export %1": "Exportar",
            }), encoding="utf-8")
            desktop = root / "chitra.desktop"
            desktop.write_text("[Desktop Entry]\nComment=Chitra\n", encoding="utf-8")

            problems = i18n.check_catalogs(i18n_dir, desktop)
            joined = "\n".join(problems)
            self.assertIn("missing key: 'Save'", joined)
            self.assertIn("placeholder mismatch", joined)
            self.assertIn("missing Comment[pt_BR]=", joined)

    def test_catalog_check_catches_unsorted_keys_and_fmt_sorts_them(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            i18n_dir = Path(tmp) / "i18n"
            i18n_dir.mkdir()
            (i18n_dir / "en.json").write_text(
                json.dumps({
                    "Zoom": "Zoom",
                    "%Ln photos": {
                        "zero": "No photos",
                        "one": "%Ln photo",
                        "two": "%Ln photos",
                        "few": "%Ln photos",
                        "many": "%Ln photos",
                        "other": "%Ln photos",
                    },
                    "Album": "Album",
                }, indent=2),
                encoding="utf-8",
            )
            problems = i18n.check_catalogs(i18n_dir)
            self.assertTrue(any("not sorted alphabetically" in p for p in problems), problems)

            changed = i18n.format_catalogs(i18n_dir)
            self.assertEqual([p.name for p in changed], ["en.json"])
            self.assertEqual(i18n.check_catalogs(i18n_dir), [])
            formatted = json.loads((i18n_dir / "en.json").read_text(encoding="utf-8"))
            self.assertEqual(list(formatted.keys()), ["%Ln photos", "Album", "Zoom"])
            # Inner CLDR plural order must stay intact (non-alphabetical: zero before one before few).
            self.assertEqual(list(formatted["%Ln photos"].keys()), ["zero", "one", "two", "few", "many", "other"])
            self.assertEqual(i18n.format_catalogs(i18n_dir), [])

    def test_catalog_check_and_fmt_reject_duplicate_keys_and_invalid_json_atomically(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            i18n_dir = Path(tmp) / "i18n"
            i18n_dir.mkdir()
            en_raw = '{\n  "Zoom": "Zoom",\n  "Album": "Album"\n}\n'
            (i18n_dir / "en.json").write_text(en_raw, encoding="utf-8")
            (i18n_dir / "fr.json").write_text('{"Album": "A", "Album": "B"}\n', encoding="utf-8")

            problems = i18n.check_catalogs(i18n_dir)
            self.assertTrue(any("fr.json" in p and "duplicate key" in p for p in problems), problems)

            with self.assertRaisesRegex(ValueError, "fr.json.*duplicate key"):
                i18n.format_catalogs(i18n_dir)
            # Atomic validation: en.json was not rewritten when fr.json failed.
            self.assertEqual((i18n_dir / "en.json").read_text(encoding="utf-8"), en_raw)

    def test_wording_check_holds_the_house_rules(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            texts = ["Couldn't save", "Could not save", "The sidecar stopped", "Pause library updates",
                     "Export photo(s)", "Couldn’t save", "Sync paused", "Raise the cache limit"]
            (Path(tmp) / "en.json").write_text(json.dumps({t: t for t in texts}), encoding="utf-8")
            problems = "\n".join(i18n.check_wording(Path(tmp)))
        for bad in texts[:5]:
            self.assertIn(repr(bad), problems)
        for good in texts[5:]:
            self.assertNotIn(repr(good), problems)


if __name__ == "__main__":
    unittest.main()
