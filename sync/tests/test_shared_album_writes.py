"""Shared Album posts against a fake sharedstreams host, behind pyicloud's real session: the
errors these tests see are the ones it raises."""

import json
import re
import tempfile
import traceback
import unittest
from pathlib import Path
from types import SimpleNamespace
from urllib.parse import parse_qs, urlsplit

import requests
from pyicloud.exceptions import (
    PyiCloudAccountLockedException,
    PyiCloudAPIResponseException,
    PyiCloudAuthRequiredException,
    PyiCloudConnectionException,
)
from pyicloud.session import PyiCloudSession
from requests.adapters import BaseAdapter

from chitra_sync import shared_album_writes as writes
from chitra_sync.server import _is_auth_error
from chitra_sync.shared_album_writes import JobStatus, SharedAlbumRefused

ALBUM = "https://sharedstreams.example.invalid/123/sharedstreams/album/"
UPLOAD_URL = "https://content.example.invalid/SECRETPATH/upload?token=SECRETTOKEN"
RECEIPT = {"referenceChecksum": "SECRETREF", "size": 5, "fileChecksum": "SECRETSUM",
           "wrappingKey": "SECRETKEY", "receipt": "SECRETRECEIPT", "somethingNew": {"kept": [1, "x"]}}
POST = ["webgetuploadurl", "upload", "webputasset"]


def reply(body, status=200, content_type="application/json"):
    response = requests.Response()
    response.status_code = status
    response.reason = "Synthetic"
    response.headers["Content-Type"] = content_type
    response._content = body if isinstance(body, bytes) else json.dumps(body).encode()
    return response


class Host(BaseAdapter):
    """The network under the session: records each request and gives its endpoint's next answer,
    the last one from then on. An answer that is an exception is raised."""

    def __init__(self):
        super().__init__()
        self.requests = []
        self.answers = {
            "webgetuploadurl": [reply({"uploadurl": UPLOAD_URL})],
            "upload": [reply({"singleFile": {**RECEIPT, "unset": None}})],
            "webputasset": [reply({"albumguid": "ALBUM", "uploadjobid": "JOB", "assetguid": "ASSET"})],
        }

    def send(self, request, **kwargs):
        body = request.body.read() if hasattr(request.body, "read") else request.body
        endpoint = urlsplit(request.url).path.rsplit("/", 1)[-1]
        self.requests.append(SimpleNamespace(endpoint=endpoint, url=request.url, body=body, method=request.method,
                                             headers=request.headers, timeout=kwargs["timeout"]))
        answers = self.answers[endpoint]
        answer = answers.pop(0) if len(answers) > 1 else answers[0]
        if isinstance(answer, Exception):
            raise answer
        answer.url = request.url  # as requests sets it, for the text of its HTTPError
        return answer

    def close(self):
        pass

    def sent(self):
        return [request.endpoint for request in self.requests]

    def json(self, index):
        return json.loads(self.requests[index].body)


class SharedAlbumCase(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.path = Path(folder.name) / "Été.jpg"
        self.path.write_bytes(b"bytes")
        account = SimpleNamespace(account_name="synthetic", requires_2sa=False)
        session = PyiCloudSession(account, "client", folder.name, verify=True)
        session.trust_env = False
        self.addCleanup(session.close)
        self.host = Host()
        session.mount("https://", self.host)
        session.mount("http://", self.host)
        self.service = SimpleNamespace(session=session, params={"clientId": "a b", "dsid": "1"})

    def post(self, **kwargs):
        kwargs.setdefault("asset_guid", writes.new_guid())
        return writes.post_file(self.service, ALBUM, "ALBUM", self.path, batch_guid="BATCH", **kwargs)

    def assert_no_secrets(self, exc):
        """Neither its text nor a logged traceback, chained errors included, gives a secret away."""
        self.assertNotIn("SECRET", str(exc))
        self.assertNotIn("SECRET", "".join(traceback.format_exception(exc)))


class PostFile(SharedAlbumCase):
    def test_a_post_sends_the_three_requests_icloud_com_does(self):
        posted = self.post()

        self.assertEqual(posted, writes.Posted(asset_guid="ASSET", job_id="JOB"))
        self.assertEqual([r.url for r in self.host.requests], [
            f"{ALBUM}webgetuploadurl?clientId=a+b&dsid=1",
            f"{UPLOAD_URL}&chunker=FIXED",
            f"{ALBUM}webputasset?clientId=a+b&dsid=1",
        ])
        self.assertEqual({r.method for r in self.host.requests}, {"POST"})
        self.assertEqual({r.timeout for r in self.host.requests}, {(10.0, 300.0)})
        for index in (0, 2):
            self.assertEqual(self.host.requests[index].headers["Content-Type"], "text/plain")
        self.assertEqual(self.host.json(0), {"albumguid": "ALBUM", "filesize": 5})
        self.assertEqual(self.host.requests[1].body, b"bytes")

        put = self.host.json(2)
        self.assertRegex(put.pop("assetguid"), r"^[0-9A-F]{8}(-[0-9A-F]{4}){3}-[0-9A-F]{12}$")  # new_guid's
        self.assertTrue(put.pop("localtimezoneid"))
        now = put["collectionmetadata"]["dateCreated"]
        self.assertRegex(now, re.compile(r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z$"))
        self.assertEqual(put, {
            "albumguid": "ALBUM", "filename": "Été.jpg", "singlefileupload": RECEIPT,
            "collectionmetadata": {"batchDateCreated": now, "dateCreated": now, "batchGUID": "BATCH"},
        })

    def test_a_post_goes_out_under_the_name_its_caller_chose(self):
        """So that the caller knows which post to look for after a failure that leaves it open."""
        self.host.answers["webputasset"] = [reply({"uploadjobid": "JOB"})]
        self.assertEqual(self.post(asset_guid="MINE").asset_guid, "MINE")
        self.assertEqual(self.host.json(2)["assetguid"], "MINE")
        self.assertNotEqual(writes.new_guid(), writes.new_guid())

    def test_a_post_can_have_another_name_than_its_file(self):
        self.post(filename="IMG_1.jpg")
        self.assertEqual(self.host.json(2)["filename"], "IMG_1.jpg")
        self.assertEqual(self.host.requests[1].body, b"bytes")

    def test_an_answer_without_an_asset_guid_means_the_one_sent(self):
        self.host.answers["webputasset"] = [reply({"uploadjobid": "JOB"})]
        self.assertEqual(self.post().asset_guid, self.host.json(2)["assetguid"])

    def test_a_put_that_fails_is_never_sent_again(self):
        for name, answer, expected in (
                ("timeout", requests.ReadTimeout("SECRETRECEIPT"), PyiCloudConnectionException),
                ("connection", requests.ConnectionError("SECRETRECEIPT"), PyiCloudConnectionException),
                ("500 json", reply({"echo": RECEIPT}, 500), PyiCloudAPIResponseException),
                ("502 html", reply(b"SECRETRECEIPT", 502, "text/html"), PyiCloudAPIResponseException),
                ("429", reply({}, 429), SharedAlbumRefused),
                ("503", reply({}, 503), SharedAlbumRefused),
                ("error in a 200", reply({"error": "no", "echo": RECEIPT}), PyiCloudAPIResponseException),
                ("not json", reply(b"SECRETRECEIPT"), ValueError),
                ("empty", reply(b""), ValueError),
                ("a list", reply([RECEIPT]), ValueError),
                ("no job", reply({"assetguid": "ASSET"}), ValueError)):
            with self.subTest(name):
                self.host.requests.clear()
                self.host.answers["webputasset"] = [answer]
                with self.assertRaises(expected) as raised:
                    self.post()
                self.assertEqual(self.host.sent(), POST)
                self.assert_no_secrets(raised.exception)

    def test_http_statuses_say_why_icloud_refused(self):
        for status, body, code in (
                (400, {}, "refused"), (403, {}, "not_allowed"), (403, {"code": 4030}, "not_allowed"),
                (403, {"code": "4036"}, "album_full"), (403, {"errorCode": 4036}, "album_full"),
                (403, {"error": {"code": 4036}}, "album_full"), (403, {"errors": [{"code": "4036"}]}, "album_full"),
                (403, {"error": "4036"}, "album_full"), (404, {}, "album_gone"), (409, {}, "refused"),
                (413, {}, "refused"), (415, {}, "unsupported"), (429, {}, "busy"), (503, {}, "busy")):
            for endpoint, sent in (("webgetuploadurl", POST[:1]), ("webputasset", POST)):
                for content_type in ("application/json", "text/html"):
                    with self.subTest(status=status, body=body, endpoint=endpoint, content_type=content_type):
                        self.host.__init__()
                        self.host.answers[endpoint] = [reply(body, status, content_type)]
                        with self.assertRaises(SharedAlbumRefused) as raised:
                            self.post()
                        self.assertEqual(raised.exception.code, code)
                        self.assertEqual(self.host.sent(), sent)

    def test_a_403_without_json_is_not_allowed(self):
        self.host.answers["webputasset"] = [reply(b"<p>4036</p>", 403, "text/html")]
        with self.assertRaises(SharedAlbumRefused) as raised:
            self.post()
        self.assertEqual(raised.exception.code, "not_allowed")

    def test_a_lost_session_is_not_a_refusal(self):
        locked = {"serviceErrors": [{"code": "-20209"}]}
        for endpoint, sent in (("webgetuploadurl", POST[:1]), ("webputasset", POST)):
            for status, body, expected in ((401, {}, PyiCloudAPIResponseException),
                                           (421, {}, PyiCloudAPIResponseException),
                                           (450, {}, PyiCloudAuthRequiredException),
                                           (403, locked, PyiCloudAccountLockedException)):
                with self.subTest(status=status, endpoint=endpoint):
                    self.host.__init__()
                    self.host.answers[endpoint] = [reply(body, status)]
                    with self.assertRaises(expected) as raised:
                        self.post()
                    self.assertEqual(self.host.sent(), sent)
                    if status != 403:
                        self.assertTrue(_is_auth_error(raised.exception))  # what the sidecar goes by

    def test_an_upload_url_that_is_not_https_gets_no_bytes(self):
        self.host.answers["webgetuploadurl"] = [reply({"uploadurl": UPLOAD_URL.replace("https", "http")})]
        with self.assertRaises(ValueError) as raised:
            self.post()
        self.assertEqual(self.host.sent(), POST[:1])
        self.assert_no_secrets(raised.exception)

    def test_an_answer_without_an_upload_url_ends_the_post(self):
        for answer in ({}, {"uploadurl": None}, {"uploadurl": ""}, []):
            with self.subTest(answer=answer):
                self.host.__init__()
                self.host.answers["webgetuploadurl"] = [reply(answer)]
                with self.assertRaises(ValueError):
                    self.post()
                self.assertEqual(self.host.sent(), POST[:1])

    def test_bytes_that_did_not_arrive_are_not_posted_and_the_url_stays_secret(self):
        for name, answer, expected in (
                ("connection", requests.ConnectionError(f"no route: {UPLOAD_URL}"), PyiCloudConnectionException),
                ("403", reply(f"bad token: {UPLOAD_URL}".encode(), 403, "text/html"), PyiCloudAPIResponseException),
                ("410", reply({}, 410), PyiCloudAPIResponseException),
                ("500", reply({"url": UPLOAD_URL}, 500), PyiCloudAPIResponseException),
                ("no receipt", reply({"singleFile": "SECRETRECEIPT"}), ValueError),
                ("not json", reply(b"SECRETRECEIPT"), ValueError)):
            with self.subTest(name):
                self.host.__init__()
                self.host.answers["upload"] = [answer]
                with self.assertRaises(expected) as raised:
                    self.post()
                self.assertEqual(self.host.sent(), POST[:2])
                self.assert_no_secrets(raised.exception)

    def test_nothing_more_is_sent_once_writes_are_off(self):
        for allowed in range(3):
            with self.subTest(allowed=allowed):
                self.host.__init__()
                with self.assertRaisesRegex(ValueError, "^iCloud writes unavailable$"):
                    self.post(authorize=lambda: len(self.host.requests) < allowed)
                self.assertEqual(self.host.sent(), POST[:allowed])


class Jobs(SharedAlbumCase):
    def setUp(self):
        super().setUp()
        self.time = 0.0
        self.slept = []

    def answer(self, *polls):
        self.host.answers["webuploadstatus"] = [
            reply([{"uploadjobid": job, "status": status} for job, status in poll.items()]) for poll in polls]

    def sleep(self, seconds):
        self.slept.append(seconds)
        self.time += seconds

    def wait(self, jobs, timeout_s=60.0, **kwargs):
        found = writes.wait_for_jobs(self.service, ALBUM, jobs, timeout_s=timeout_s, sleep=self.sleep,
                                     clock=lambda: self.time, **kwargs)
        return {job: status.status for job, status in found.items()}

    def test_upload_status_reads_each_job(self):
        self.host.answers["webuploadstatus"] = [reply([
            {"uploadjobid": "a", "status": "IN_PROGRESS", "progress": 40},
            {"uploadjobid": "b", "status": "ERROR", "reason": "too long"},
            {"uploadjobid": "c", "status": "SOMETHING_NEW", "progress": "?"},
            {"uploadjobid": "not ours", "status": "COMPLETED"}, "junk"])]
        found = writes.upload_status(self.service, ALBUM, ["a", "b", "c", "left out"])
        self.assertEqual(found, {"a": JobStatus("IN_PROGRESS", progress=40.0), "b": JobStatus("ERROR", "too long"),
                                 "c": JobStatus("UNKNOWN")})
        self.assertEqual(self.host.requests[0].url, f"{ALBUM}webuploadstatus?clientId=a+b&dsid=1")
        self.assertEqual(self.host.json(0), {"uploadjobids": ["a", "b", "c", "left out"]})

    def test_a_status_answer_that_is_not_a_list_raises(self):
        self.host.answers["webuploadstatus"] = [reply({})]
        with self.assertRaises(ValueError):
            writes.upload_status(self.service, ALBUM, ["a"])

    def test_waits_until_every_job_is_done_and_asks_only_about_the_rest(self):
        self.answer({"a": "IN_PROGRESS", "b": "ERROR"}, {"a": "IN_PROGRESS"}, {"a": "COMPLETED"})
        self.assertEqual(self.wait(["a", "b"]), {"a": "COMPLETED", "b": "ERROR"})
        self.assertEqual([self.host.json(i)["uploadjobids"] for i in range(3)], [["a", "b"], ["a"], ["a"]])
        self.assertEqual(self.slept, [2.0, 2.0])

    def test_gives_up_at_the_timeout_with_what_is_known(self):
        self.answer({"a": "IN_PROGRESS", "b": "COMPLETED"})
        self.assertEqual(self.wait(["a", "b", "never"], timeout_s=5.0),
                         {"a": "IN_PROGRESS", "b": "COMPLETED", "never": "UNKNOWN"})
        self.assertEqual(self.slept, [2.0, 2.0, 1.0])

    def test_a_job_missing_from_the_first_answers_is_waited_for(self):
        self.answer({}, {"a": "COMPLETED"})
        self.assertEqual(self.wait(["a"]), {"a": "COMPLETED"})

    def test_stops_polling_once_writes_are_off(self):
        self.answer({"a": "IN_PROGRESS"})
        with self.assertRaisesRegex(ValueError, "^iCloud writes unavailable$"):
            self.wait(["a"], authorize=lambda: len(self.host.requests) < 2)
        self.assertEqual(len(self.host.requests), 2)

    def test_no_jobs_need_no_request(self):
        self.assertEqual(self.wait([]), {})
        self.assertEqual(writes.upload_status(self.service, ALBUM, []), {})
        self.assertEqual(self.host.requests, [])


class DeleteAssets(SharedAlbumCase):
    def delete(self, answer, guids):
        self.host.answers["deleteassets"] = [reply(answer)]
        return writes.delete_assets(self.service, ALBUM, "ALBUM", guids)

    def test_says_which_posts_are_gone(self):
        self.assertEqual(self.delete([{"assetguid": "a", "success": "1"}], ["a"]), {"a": True})
        self.assertEqual(self.host.requests[0].url, f"{ALBUM}deleteassets?clientId=a+b&dsid=1")
        self.assertEqual(self.host.json(0), {"albumguid": "ALBUM", "assets": ["a"]})

    def test_one_refused_is_not_gone_and_one_left_out_is_left_out(self):
        answer = [{"assetguid": "a", "success": "1"}, {"assetguid": "b", "success": "0", "reason": "no"},
                  {"assetguid": "not asked", "success": "1"}]
        self.assertEqual(self.delete(answer, ["a", "b", "c"]), {"a": True, "b": False})
        self.assertEqual(self.delete([], ["a"]), {})
        for unclear in ({}, {"success": None}, {"success": "?"}):  # it may be gone: not a refusal
            self.assertEqual(self.delete([{"assetguid": "a", **unclear}], ["a"]), {})

    def test_an_answer_that_is_not_a_list_raises(self):
        with self.assertRaises(ValueError):
            self.delete({}, ["a"])

    def test_a_clear_refusal_is_told_from_an_unclear_failure_and_neither_is_sent_again(self):
        for name, answer, expected, code in (
                ("400", reply({}, 400), SharedAlbumRefused, "refused"),
                ("403", reply({"echo": "SECRET"}, 403), SharedAlbumRefused, "not_allowed"),
                ("404", reply({}, 404), SharedAlbumRefused, "album_gone"),
                ("503", reply({}, 503), SharedAlbumRefused, "busy"),
                ("500", reply({"echo": "SECRET"}, 500), PyiCloudAPIResponseException, None),
                ("401", reply({}, 401), PyiCloudAPIResponseException, None),
                ("timeout", requests.ReadTimeout("no answer"), PyiCloudConnectionException, None),
                ("not json", reply(b"SECRET"), ValueError, None)):
            with self.subTest(name):
                self.host.__init__()
                self.host.answers["deleteassets"] = [answer]
                with self.assertRaises(expected) as raised:
                    writes.delete_assets(self.service, ALBUM, "ALBUM", ["a"])
                if code:
                    self.assertEqual(raised.exception.code, code)
                self.assertEqual(_is_auth_error(raised.exception), name == "401")
                self.assertEqual(self.host.sent(), ["deleteassets"])
                self.assert_no_secrets(raised.exception)

    def test_nothing_to_delete_needs_no_request(self):
        self.assertEqual(self.delete([], []), {})
        self.assertEqual(self.host.requests, [])


class CallerId(SharedAlbumCase):
    def test_is_read_from_the_albums_listing(self):
        for answer, expected in (({"albums": [], "callerId": "ME"}, "ME"), ({"albums": [], "callerId": 12}, "12"),
                                 ({"albums": []}, "")):
            with self.subTest(answer=answer):
                self.host.__init__()
                self.host.answers["webgetalbumslist"] = [reply(answer)]
                self.assertEqual(writes.caller_id(self.service, ALBUM), expected)
                self.assertEqual(self.host.requests[0].url, f"{ALBUM}webgetalbumslist?clientId=a+b&dsid=1")
        self.host.answers["webgetalbumslist"] = [reply([])]
        with self.assertRaises(ValueError):
            writes.caller_id(self.service, ALBUM)


class MayPost(unittest.TestCase):
    def test_only_to_our_own_albums_and_ones_open_to_subscribers(self):
        for contributions, subscriber in (("1", True), (True, True), ("0", False), (False, False), (None, False)):
            for sharing, expected in (("owned", True), ("subscribed", subscriber)):
                with self.subTest(sharing=sharing, contributions=contributions):
                    album = SimpleNamespace(sharing_type=sharing, allow_contributions=contributions,
                                            is_web_upload_supported=True)
                    self.assertIs(writes.may_post(album), expected)

    def test_only_to_albums_that_take_uploads_from_the_web(self):
        for web, expected in ((True, True), ("1", True), ("true", True), (False, False), ("0", False), (None, False)):
            for sharing in ("owned", "subscribed"):
                with self.subTest(web=web, sharing=sharing):
                    album = SimpleNamespace(sharing_type=sharing, allow_contributions="1", is_web_upload_supported=web)
                    self.assertIs(writes.may_post(album), expected)
        self.assertIs(writes.may_post(SimpleNamespace(sharing_type="owned", allow_contributions="1")), False)

    def test_an_album_that_does_not_say_takes_none(self):
        """Every listing asks, so the sync must not fail over an album without these."""
        self.assertIs(writes.may_post(SimpleNamespace()), False)


if __name__ == "__main__":
    unittest.main()
