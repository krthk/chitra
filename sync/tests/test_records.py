"""Stateless CloudKit record parsing (chitra_sync.records), without a server."""

from __future__ import annotations

import subprocess
import sys
import time
import unittest
from types import SimpleNamespace

from chitra_sync import records

URL = "https://cvws.icloud-content.com/B/original"


class RecordsTests(unittest.TestCase):
    def test_importing_records_pulls_in_no_sidecar_module_that_uses_it(self) -> None:
        loaded = subprocess.run(
            [sys.executable, "-c", "import sys, chitra_sync.records; print(*sys.modules)"],
            capture_output=True, text=True, check=True,
        ).stdout.split()
        self.assertNotIn("chitra_sync.server", loaded)

    def test_a_field_reads_the_same_from_each_record_shape(self) -> None:
        typed = SimpleNamespace(fields=SimpleNamespace(get_value={"isFavorite": 1}.get))
        for record in ({"fields": {"isFavorite": {"value": 1}}}, {"isFavorite": 1}, typed):
            self.assertEqual(records._field_val(record, "isFavorite"), 1)
            self.assertEqual(records._field_val(record, "isHidden", "absent"), "absent")

    def test_an_original_link_says_when_it_ends_only_within_a_day(self) -> None:
        def link(url: str) -> dict | None:
            field = {"downloadURL": url, "size": 7}
            return records._original_link(SimpleNamespace(master_record={"resOriginalRes": field}))

        soon = int(time.time()) + 600
        self.assertEqual(link(f"{URL}?e={soon}"), {"url": f"{URL}?e={soon}", "size": 7, "expires": soon})
        self.assertEqual(link(f"{URL}?e={soon + 2 * 86400}"), {"url": f"{URL}?e={soon + 2 * 86400}", "size": 7})
        self.assertIsNone(link("https://example.com/original"))  # not an Apple host

    def test_relation_record_names_split_at_the_first_separator(self) -> None:
        self.assertEqual(records._parse_relation_record_name("item-IN-album"), ("item", "album"))
        for bad in ("item", "-IN-album", "item-IN-"):
            self.assertIsNone(records._parse_relation_record_name(bad))


if __name__ == "__main__":
    unittest.main()
