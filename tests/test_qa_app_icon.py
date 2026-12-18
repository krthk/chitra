"""Chitra's app icon: the default every desktop shows and Omarchy's themed templates."""
import importlib.util
from pathlib import Path
import re
import unittest
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("build_icon", ROOT / "tools/icon/build_icon.py")
build_icon = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(build_icon)

TEMPLATES = {name: ROOT / f"share/omarchy/icons/{name}/chitra.svg.tpl" for name in ("papercraft", "arcade")}
# The roles omarchy-theme-icon-palette gives a template; any other token renders as is.
ROLES = {"icon_main", "icon_main_end", "icon_mark", "icon_paper", "icon_body", "icon_edge",
         "icon_ink", "icon_shadow", "icon_contrast", "icon_red", "icon_orange"}
# Omarchy's shell and Qt draw icons with QtSvg, which ignores or misdraws these; a clip
# trims nothing there, and text depends on fonts the desktop may lack.
UNSAFE = {"clipPath", "mask", "filter", "pattern", "image", "text", "style", "script", "foreignObject"}
SVG = "{http://www.w3.org/2000/svg}"


class AppIconTests(unittest.TestCase):
    def test_generated_icons_match_their_sources(self):
        # Edit the papercraft template or the pixel map, then run tools/icon/build_icon.py.
        self.assertEqual(build_icon.main(["build_icon.py", "--check"]), 0)

    def test_templates_use_only_omarchy_icon_roles(self):
        for name, path in TEMPLATES.items():
            with self.subTest(name):
                text = path.read_text()
                tokens = set(re.findall(r"\{\{\s*([^}]*?)\s*\}\}", text))
                self.assertTrue(tokens)
                self.assertLessEqual(tokens, ROLES)
                # What is left once the tokens are filled is the drawing: nothing else in braces.
                self.assertNotIn("{", build_icon.render(text, build_icon.PALETTE))

    def test_icons_are_plain_512_unit_drawings(self):
        for path in [*TEMPLATES.values(), ROOT / "share/chitra.svg"]:
            with self.subTest(path.name, parent=path.parent.name):
                svg = ET.fromstring(build_icon.render(path.read_text(), build_icon.PALETTE))
                self.assertEqual(svg.tag, SVG + "svg")
                self.assertEqual(svg.get("viewBox"), "0 0 512 512")
                self.assertEqual(svg.findtext(SVG + "title"), "Chitra")
                tags = {element.tag.removeprefix(SVG) for element in svg.iter()}
                self.assertFalse(tags & UNSAFE, tags & UNSAFE)
                self.assertNotIn("href", path.read_text())

    def test_pixel_map_is_a_balanced_16_by_16_grid(self):
        rows = build_icon.PIXELS.splitlines()
        self.assertEqual([len(row) for row in rows], [16] * 16)
        self.assertLessEqual(set("".join(rows)), set(".MTBK"))
        # A quarter turn leaves the flower as it was, so no petal sits off center.
        self.assertEqual(rows, ["".join(row[c] for row in reversed(rows)) for c in range(16)])

    def test_package_installs_the_templates_where_omarchy_reads_them(self):
        recipe = (ROOT / "packaging/PKGBUILD.in").read_text()
        for name, path in TEMPLATES.items():
            with self.subTest(name):
                self.assertIn(f'install -Dm644 -t "$pkgdir/usr/share/omarchy/icons/{name}" '
                              f"{path.relative_to(ROOT)}\n", recipe)


if __name__ == "__main__":
    unittest.main()
