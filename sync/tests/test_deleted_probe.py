"""The read-only Recently Deleted probe (#24) against a fake CloudKit: never the network."""

import contextlib
import io
import json
import tempfile
import unittest
from pathlib import Path

from chitra_sync import deleted_probe as probe
from chitra_sync.probe import _discover_libraries
from test_libraries import DELETED_INDEX, CloudKitHosts

NOW_MS = 1_800_000_000_000 - 12 * 86_400_000  # the fake's dateExpunged is 12 days ahead


class DeletedProbeTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.hosts = CloudKitHosts(self._tmp.name)
        self.hosts.deleted_in = {"PrimarySync": ["SECRET-1", "SECRET-2"]}

    def libraries(self) -> dict:
        return _discover_libraries(self.hosts.photos)

    def test_it_reports_names_types_and_yes_or_no_for_every_zone(self) -> None:
        report = probe.run(self.libraries(), NOW_MS)
        self.assertEqual(sorted(report["zones"]), [
            "personal", "shared-library-1", "shared-library-2"])
        personal = report["zones"]["personal"]
        self.assertEqual(personal["index_answers"], "yes")
        self.assertEqual(personal["has_records"], "yes")
        self.assertEqual(personal["record_types"], ["CPLAsset", "CPLMaster"])
        self.assertEqual(personal["field_types"]["isDeleted"], "INT64")
        self.assertEqual(personal["field_types"]["dateExpunged"], "TIMESTAMP")
        self.assertIsNone(personal["field_types"]["isExpunged"])
        self.assertEqual(personal["every_record_is_deleted"], "yes")
        self.assertEqual(personal["dateExpunged_in_the_future"], "yes")
        self.assertEqual(personal["dateExpunged_within_41_days_ahead"], "yes")
        self.assertEqual(personal["second_page_empty"], "yes")
        empty = report["zones"]["shared-library-1"]
        self.assertEqual((empty["index_answers"], empty["has_records"]), ("yes", "no"))
        self.assertTrue(report["ok"])

    def test_it_only_reads(self) -> None:
        probe.run(self.libraries(), NOW_MS)
        endpoints = {endpoint for _, endpoint, _ in self.hosts.requests}
        self.assertLessEqual(endpoints, {"/zones/list", "/records/query", "/records/lookup"})
        self.assertTrue(all(b["query"]["recordType"] == DELETED_INDEX for _, b in self.hosts.sent("/records/query")))

    def test_a_zone_whose_index_does_not_answer_says_so_with_the_code_alone(self) -> None:
        self.hosts.deleted_listing_answers = [(400, {"serverErrorCode": "BAD_REQUEST", "reason": "SECRET-REASON"})]
        report = probe.run(self.libraries(), NOW_MS)
        self.assertEqual(report["zones"]["personal"], {"index_answers": "no", "index_error": "BAD_REQUEST"})
        self.assertFalse(report["ok"])

    def test_the_report_and_output_hold_nothing_from_the_library(self) -> None:
        out = Path(self._tmp.name) / "report.json"
        printed = io.StringIO()
        with contextlib.redirect_stdout(printed):
            code = probe.main(["--report", str(out)], env={}, open_libraries_fn=lambda _dir: self.libraries())
        self.assertEqual(code, 0)
        text = out.read_text()
        self.assertEqual(printed.getvalue(), text)
        for secret in ("SECRET", "1800000000000", "2027", "PrimarySync", "SharedSync", "_owner", "tok-"):
            self.assertNotIn(secret, text)
        self.assertEqual(json.loads(text)["writes"], "none")

    def test_it_refuses_in_ci_and_offline(self) -> None:
        for var in ("CI", "CHITRA_OFFLINE"):
            out = Path(self._tmp.name) / f"{var}.json"
            self.assertEqual(probe.main(["--report", str(out)], env={var: "1"},
                                        open_libraries_fn=lambda _dir: self.fail("opened")), 2)
            self.assertFalse(out.exists())


if __name__ == "__main__":
    unittest.main()
