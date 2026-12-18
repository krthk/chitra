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
# What omarchy-theme-icon-palette (Omarchy 4.6) gives the themes where the icon is
# hardest to read: light ones, whose paper is the background, and Flexoki Light, whose
# highlight is a light gold. bg is the theme's background, which the launcher shows.
HARD_THEMES = {
    "catppuccin-latte": dict(bg="#eff1f5", main="#1e66f5", mark="#8839ef", paper="#eff1f5", contrast="#4c4f69", body="#dce0e8"),
    "flexoki-light": dict(bg="#fffcf0", main="#205ea6", mark="#d0a215", paper="#fffcf0", contrast="#100f0f", body="#e6e4d9"),
    "lupine": dict(bg="#fafafa", main="#3264eb", mark="#b363ff", paper="#fafafa", contrast="#212121", body="#f5f5f5"),
    "rose-pine": dict(bg="#faf4ed", main="#56949f", mark="#907aa9", paper="#faf4ed", contrast="#575279", body="#f2e9e1"),
    "white": dict(bg="#ffffff", main="#1a1a1a", mark="#404040", paper="#ffffff", contrast="#000000", body="#c0c0c0"),
    "ristretto": dict(bg="#2c2525", main="#f38d70", mark="#f9cc6c", paper="#e6d9db", contrast="#181414", body="#2c2525"),
}


def luminance(color):
    channels = [int(color[i:i + 2], 16) / 255 for i in (1, 3, 5)]
    r, g, b = (c / 12.92 if c <= 0.03928 else ((c + 0.055) / 1.055) ** 2.4 for c in channels)
    return 0.2126 * r + 0.7152 * g + 0.0722 * b


def contrast(a, b):
    high, low = sorted((luminance(a), luminance(b)), reverse=True)
    return (high + 0.05) / (low + 0.05)


def over(top, opacity, base):
    """top drawn at opacity over base."""
    mixed = (int(base[i:i + 2], 16) * (1 - opacity) + int(top[i:i + 2], 16) * opacity for i in (1, 3, 5))
    return "#" + "".join(f"{round(c):02x}" for c in mixed)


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

    def test_icon_keeps_three_to_one_contrast_in_the_hardest_themes(self):
        # 3:1 is WCAG's floor for the parts of a graphic needed to make it out. Read
        # from the drawing which roles fill which part, so a recolor is checked too.
        svg = ET.fromstring(TEMPLATES["papercraft"].read_text())
        role = lambda value: re.fullmatch(r"\{\{ icon_(\w+) \}\}", value).group(1)
        disc = next(c for c in svg.iter(SVG + "circle") if c.get("r") == "92" and c.get("stroke"))
        blade_layers = [c for c in svg.iter(SVG + "circle") if c.get("r") == "79"]
        for theme, colors in HARD_THEMES.items():
            with self.subTest(theme):
                blades = colors["bg"]
                for layer in blade_layers:
                    blades = over(colors[role(layer.get("fill"))], float(layer.get("opacity", 1)), blades)
                # The iris's blades against its disc.
                self.assertGreaterEqual(contrast(blades, colors[role(disc.get("fill"))]), 3)
                # The front petals, and the rim that outlines those behind, against the launcher.
                self.assertGreaterEqual(contrast(colors["main"], colors["bg"]), 3)
        self.assertEqual(len([g for g in svg.iter(SVG + "g") if g.get("stroke") == "url(#main)"]), 1)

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
