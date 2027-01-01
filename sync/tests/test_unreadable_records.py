"""A record that pyicloud can't parse (#974). It refuses the whole answer that has one, which must not
hold up the other records of the answer, nor what comes after it."""

from __future__ import annotations

import json
import tempfile
import unittest
from types import SimpleNamespace
from typing import Any
from unittest.mock import patch

from fake_cloudkit import FACE_OF_PERSON, FakeTransport, real_session
from pyicloud.common.cloudkit.models import CKZoneIDReq
from pyicloud.services.photos.client import PhotosCloudKitClient
from pyicloud.services.photos.exceptions import PhotosApiError
from scale_harness import LiveSyncCase

from chitra_sync import reading as reading_mod
from chitra_sync.records import UnreadableRecord, readable_records


class UnreadableRecordTests(LiveSyncCase):
    REQUESTS = "bursts_requests"

    def setUp(self) -> None:
        super().setUp()
        self.zone.asset_details.clear()  # no bursts: their pass reads the changes too
        self.sync()

    def change(self, *keys: int) -> None:
        for key in keys:
            self.zone.overrides.setdefault(key, {})["favorite"] = True
            self.zone._log_asset(key, with_master=False)

    def sync_skips(self, on_rpc: Any = None) -> list[tuple[str, ...]]:
        """One sync. The type, the reason and the name of what it skipped, once each: the passes that read
        a photo's faces and its burst skip it too."""
        with patch.object(self.srv, "_record_skip", wraps=self.srv._record_skip) as skip:
            self.sync(on_rpc)
        return list(dict.fromkeys(call.args[:3] for call in skip.call_args_list))

    def favorites(self, *keys: int) -> list[bool]:
        found = dict(self.sql("SELECT asset_id, is_favorite FROM assets WHERE is_deleted = 0"))
        return [bool(found[self.zone.asset_name(key)]) for key in keys]

    def token(self) -> str:
        return self.sql("SELECT sync_token FROM sync_zones WHERE zone_name = ?", self.zone.name)[0][0]

    def end(self) -> str:
        return self.zone.token(len(self.zone.changes))

    def test_a_changed_photo_does_not_hold_up_the_others(self) -> None:
        for where, bad in (("alone on the first page", 2), ("amid others", 7), ("the last", 12)):
            with self.subTest(where):
                self.setUp()
                keys = [1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12]
                keys = [bad, *(k for k in keys if k != bad)] if bad == 2 else keys
                self.assertNotIn(True, self.favorites(*keys))
                self.zone.unreadable.add(self.zone.asset_name(bad))
                self.change(*keys)
                queries = self.zone.rpc_counts["query"]
                self.assertEqual(self.sync_skips(), [("CPLAsset", "ValidationError", self.zone.asset_name(bad))])
                self.assertEqual(self.favorites(*keys), [key != bad for key in keys], "the bad one stays as it was")
                self.assertEqual(self.token(), self.end())
                self.assertEqual(self.zone.rpc_counts["query"], queries, "not by reading the library again")
                self.assertEqual(self.sync_skips(), [], "once")

                self.zone.unreadable.clear()
                self.change(bad)
                self.assertEqual(self.sync_skips(), [])
                self.assertEqual(self.favorites(bad), [True], "its next change brings it")

    def test_the_master_of_a_changed_photo(self) -> None:
        for with_master in (False, True):  # asked for with a lookup, or in the page before its photo
            with self.subTest(with_master=with_master):
                self.setUp()
                self.zone.unreadable.add(self.zone.master_name(2))
                self.change(1)
                if with_master:
                    self.zone.changes.append((self.zone.master_name(2), "CPLMaster", False))
                self.change(2, 3, 5, 6)
                self.assertEqual(self.sync_skips(), [("CPLAsset", "ValidationError", self.zone.asset_name(2))])
                self.assertEqual(self.favorites(1, 2, 3, 5, 6), [True, False, True, True, True])
                self.assertEqual(self.token(), self.end())

    def test_a_deletion_on_the_same_page(self) -> None:
        deleted, bad = self.zone.asset_name(2), self.zone.asset_name(3)
        self.zone.changes_page = 20
        self.zone.remove_permanently([2])
        self.zone.unreadable |= {deleted, bad}  # a deletion is one whatever else its record holds
        self.change(3)
        self.assertEqual(self.sync_skips(), [("CPLAsset", "ValidationError", bad)])
        self.assertEqual(self.sql("SELECT asset_id, is_deleted FROM assets WHERE asset_id IN (?, ?)"
                                  " ORDER BY asset_id", deleted, bad), [(deleted, 1), (bad, 0)])

    def test_a_throttled_lookup_beside_it_keeps_the_position(self) -> None:
        self.zone.unreadable.add(self.zone.asset_name(2))
        self.change(1, 2, 3)
        self.zone.feed_errors[self.zone.asset_name(3)] = "INTERNAL_ERROR"  # only a lookup can tell
        self.zone.record_errors[self.zone.asset_name(3)] = "THROTTLED"
        before = self.token()
        with patch.object(reading_mod, "_retry_transient", lambda ask, **_: ask()):
            self.sync()
        self.assertEqual(self.token(), before)
        self.zone.feed_errors.clear()
        self.zone.record_errors.clear()
        self.assertEqual(self.sync_skips(), [("CPLAsset", "ValidationError", self.zone.asset_name(2))])
        self.assertEqual((self.favorites(1, 2, 3), self.token()), ([True, False, True], self.end()))

    def test_a_person_and_a_photos_faces(self) -> None:
        self.zone.set_person("P1", "Ada")
        self.zone.set_person("P2", "Grace")
        bad, good = self.zone.asset_name(2), self.zone.asset_name(3)
        for name in (bad, good):
            self.zone.set_faces(name, FACE_OF_PERSON)
        self.change(2, 3)
        self.sync()
        in_photos = "SELECT asset_id, person_id FROM asset_faces ORDER BY asset_id"
        self.assertEqual(self.sql(in_photos), [(bad, "person"), (good, "person")])
        for name in (bad, good):
            self.zone.set_faces(name, FACE_OF_PERSON.replace(b"person", b"friend"))
        self.zone.unreadable |= {"P1", bad}
        self.zone.set_person("P1", "Ada L")
        self.zone.set_person("P2", "Grace H")
        self.zone.set_person("P3", "Mary")
        self.change(2, 3)
        skips = self.sync_skips()
        self.assertEqual(self.sql("SELECT full_name FROM people ORDER BY person_id"), [("Ada",), ("Grace H",), ("Mary",)])
        self.assertIn(("CPLPerson", "ValidationError", "P1"), skips)
        self.assertEqual(self.sql(in_photos), [(bad, "person"), (good, "friend")], "the bad one keeps its faces")
        self.assertEqual(self.sql("SELECT people_backfilled, faces_backfilled FROM sync_zones WHERE zone_name = ?",
                                  self.zone.name), [(1, 1)])

    def test_a_backfill_passes_over_it(self) -> None:
        self.zone.unreadable.add(self.zone.asset_name(2))
        self.sql("UPDATE sync_zones SET details_backfilled = 0, details_backfill_rowid = 0")
        self.sql("DELETE FROM asset_details")
        self.assertEqual(self.sync_skips(), [("CPLAsset", "ValidationError", self.zone.asset_name(2))])
        self.assertEqual(self.sql("SELECT details_backfilled FROM sync_zones WHERE zone_name = ?", self.zone.name), [(1,)])
        stored = {name for name, in self.sql("SELECT asset_id FROM asset_details")}
        self.assertEqual({self.zone.asset_name(k) for k in range(20)} - stored, {self.zone.asset_name(2)})


class ReadableRecordsTests(unittest.TestCase):
    BAD = {"recordName": "A2", "recordType": "CPLAsset", "fields": {
        "isFavorite": {"type": "INT64", "value": 1}, "isHidden": {"type": "INT64", "value": "my secret"}}}

    def test_an_answer_that_pyicloud_itself_refuses(self) -> None:
        good = {"recordName": "A1", "recordType": "CPLAsset", "fields": {}}
        later = {"recordName": "A3", "recordType": "CPLAsset", "fields": {}}
        pages = [{"zones": [{"zoneID": {"zoneName": "PrimarySync"}, "syncToken": token, "moreComing": more,
                             "records": records}]}
                 for token, more, records in (("one", True, [good]), ("two", True, [self.BAD, good]), ("end", False, [later]))]
        answers = [*pages, {"records": [good, self.BAD]}, {"records": "none"}]
        with tempfile.TemporaryDirectory() as tmp:
            transport = FakeTransport(*[(200, json.dumps(answer).encode()) for answer in answers])
            client = PhotosCloudKitClient(
                base_url="https://cloudkit.invalid", session=real_session(tmp, transport), base_params={})
            lib = SimpleNamespace(zone_id={"zoneName": "PrimarySync"}, all=SimpleNamespace(_client=client))
            changes = [change[:-1] for change in reading_mod._zone_changes(lib, "old")]
            zone = CKZoneIDReq(zoneName="PrimarySync")
            found = reading_mod._lookup_records(client, ["A1", "A2"], zone)
            with self.assertRaises(PhotosApiError):  # more than a record is bad
                reading_mod._lookup_records(client, ["A1"], zone)
            for records in ("none", {}, {"recordName": "A1"}):  # no list: nobody knows what changed
                transport.answer = lambda _request, records=records: (200, json.dumps({"zones": [{
                    "zoneID": {"zoneName": "PrimarySync"}, "syncToken": "new", "records": records}]}).encode())
                with self.subTest(records=records), self.assertRaises(PhotosApiError):
                    list(reading_mod._zone_changes(lib, "old"))
        self.assertEqual(changes, [("A1", "CPLAsset", False, False, "one"), ("A2", "CPLAsset", False, False, "two"),
                                   ("A1", "CPLAsset", False, False, "two"), ("A3", "CPLAsset", False, False, "end")])
        self.assertEqual([rec.recordName for rec in found], ["A1", "A2"])
        self.assertEqual([json.loads(sent.body)["zones"][0]["syncToken"] for sent in transport.requests[:3]],
                         ["old", "one", "two"])

    def test_a_bad_error_entry_keeps_its_code(self) -> None:
        (busy,) = readable_records([{"recordName": "A1", "serverErrorCode": "THROTTLED", "reason": {"not": "a text"}}])
        self.assertEqual((busy.recordName, busy.serverErrorCode), ("A1", "THROTTLED"))
        self.assertNotIsInstance(busy, UnreadableRecord)

    def test_what_is_bad_is_said_without_its_value(self) -> None:
        good = {"recordName": "A1", "recordType": "CPLAsset", "fields": {"isFavorite": {"type": "INT64", "value": 1}}}
        gone, error = {"recordName": "A3", "deleted": True}, {"recordName": "A4", "serverErrorCode": "THROTTLED"}
        read = readable_records([good, self.BAD, gone, error, "not a record"])
        self.assertEqual([rec.recordName for rec in read], ["A1", "A2", "A3", "A4", None])
        self.assertEqual([isinstance(rec, UnreadableRecord) for rec in read], [False, True, False, False, True])
        self.assertEqual((read[0].fields.get_value("isFavorite"), read[3].serverErrorCode), (1, "THROTTLED"))
        self.assertEqual(read[1].kind, "CPLAsset")
        self.assertIn("isHidden", read[1].reason)
        self.assertNotIn("secret", read[1].reason)
        self.assertFalse(hasattr(read[1], "recordType"), "a reader that goes by the type would take it for whole")


if __name__ == "__main__":
    unittest.main()
