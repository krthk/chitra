"""The image index worker (#435) with a stand-in model: no download, no onnxruntime, no GPU.
tests/test_index_model.py runs the real model."""
from base64 import b64encode
from collections import Counter
import contextlib
from functools import partial
import io
import json
import os
from pathlib import Path
import random
import re
import signal
import sqlite3
import subprocess
import sys
import time
import tomllib
import types
import unittest
from unittest import mock

from index_worker import (ROOT, WORKER, FakeFaceReader, FakeImages, FakeModel, FakeReader, WorkerTest, chitra_index, gpu_problem,
                          nvidia, vector)


class IndexTest(WorkerTest):
    def test_build_adds_only_photos_not_yet_indexed(self):
        for i in range(5):
            self.library.add(f"p{i}", b"1 0 0 %d" % i)
        self.assertEqual(self.build()["indexed"], 5)
        self.library.add("new", b"0 1 0 0")
        self.model.embedded.clear()
        done = self.build()
        self.assertEqual((done["indexed"], len(self.model.embedded)), (1, 1))
        self.assertEqual(self.library.indexed(), {"p0", "p1", "p2", "p3", "p4", "new"})

    def test_limit_takes_the_newest_and_reports_the_rest(self):
        for i in range(4):
            self.library.add(f"p{i}", b"1 0 0 0", capture_epoch_ms=i)
        self.assertEqual(self.build("--limit", "3")["pending"], 1)
        self.assertEqual(self.library.indexed(), {"p1", "p2", "p3"})

    def test_newest_first_whatever_index_sqlite_reads(self):
        for i in (3, 0, 2, 1):
            self.library.add(f"p{i}", b"1 0 0 0", capture_epoch_ms=i, local_day=-i)
        self.library.sql("DROP INDEX idx_assets_source_sort")
        self.library.sql("DROP INDEX idx_assets_active_sort")
        self.assertEqual([p.asset_id for p in chitra_index.live_photos(self.library.catalog)], ["p3", "p2", "p1", "p0"])

    def test_a_gpu_that_fails_midway_hands_over_to_the_cpu(self):
        for i in range(14):
            self.library.add(f"p{i}", b"1 0 %d 0" % i)
        chitra_index.gpu_problem.return_value = None
        embed, batches = FakeImages.embed, []

        def fail_on_second_batch(images, batch):
            if images.provider == "cuda" and images.batches == 1:
                raise RuntimeError("out of memory")
            batches.append((images.provider, len(batch)))
            return embed(images, batch)

        self.patch(FakeImages, "embed", autospec=True, side_effect=fail_on_second_batch)
        self.patch(FakeImages, "on_gpu", new=4)
        code, lines = self.run_worker("build", "--json-progress")
        self.assertEqual(code, 0, lines)
        self.assertEqual([(e["event"], e.get("stage") or e.get("code")) for e in lines if e["event"] in ("start", "warning", "done")],
                         [("start", "images"), ("warning", "gpu_runtime"), ("start", "faces"), ("start", "text"), ("done", None)])
        self.assertEqual((lines[0]["provider"], lines[-1]["provider"], lines[-1]["indexed"]), ("cuda", "fake", 14))
        self.assertEqual(self.library.indexed(), {f"p{i}" for i in range(14)})
        # The batch that failed goes to the CPU as it is; after it the CPU gets its own, smaller batches.
        self.assertEqual(batches, [("cuda", 4), ("fake", 4), ("fake", 2), ("fake", 2), ("fake", 2)])

    def test_the_restart_on_the_gpu_runtime_keeps_the_priority_it_has(self):
        self.build()
        self.nice.assert_called_once_with(10)
        with mock.patch.dict(os.environ, {chitra_index.GPU_ENV_MARKER: "1"}):
            self.build()
        self.nice.assert_called_once()

    def test_a_build_restarts_on_the_gpu_runtime_or_says_why_not(self):
        self.library.add("p", b"1 0 0 0")
        chitra_index.gpu_problem.return_value = None
        self.patch(FakeModel, "gpu_runtime", new=True)
        uv = self.patch(chitra_index, "uv_path", return_value="/uv")
        run = self.patch(chitra_index.subprocess, "run", return_value=mock.Mock(returncode=0))
        execve = self.patch(os, "execve", side_effect=chitra_index.Cancelled)  # this process is no more
        self.assertFails("cancelled", "build", "--json-progress")
        command = execve.call_args.args[1]
        self.assertEqual([command[at + 1] for at, arg in enumerate(command) if arg == "--with"], chitra_index.GPU_DEPENDENCIES)
        self.assertEqual(command[command.index("python"):][:3], ["python", str(WORKER), "build"])
        run.return_value.returncode = 1
        for uv.return_value, reason in ((None, "uv not found"), ("/uv", "The GPU runtime couldn't be installed")):
            self.library.add(reason, b"1 0 0 0")
            code, events = self.run_worker("build", "--json-progress")
            self.assertEqual((code, [event["message"] for event in events if event["event"] == "warning"]),
                             (0, [f"{reason}, using the CPU"]))
        execve.assert_called_once()

    def test_a_build_leaves_an_old_gpu_or_driver_alone(self):
        """It uses the processor, without a word and without downloading the GPU runtime."""
        chitra_index.gpu_problem.side_effect = gpu_problem
        self.patch(FakeModel, "gpu_runtime", new=True)
        restart = self.patch(chitra_index, "restart_on_gpu_runtime", return_value="tried")
        for capability, version, tried in (((6, 1), 13000, 0), ((8, 0), 12080, 0), ((7, 5), 13000, 1), (None, 13000, 1)):
            with self.subTest(capability=capability, version=version), nvidia(capability, version):
                restart.reset_mock()
                self.library.add(f"{capability} {version}", b"1 0 0 0")
                code, events = self.run_worker("build", "--json-progress")
                self.assertEqual((code, len([event for event in events if event["event"] == "warning"])), (0, tried))
                self.assertEqual(restart.call_count, tried)

    def test_status_says_whether_the_gpu_runtime_is_here(self):
        self.assertIs(self.status()["gpu_runtime_downloaded"], False)  # no GPU
        chitra_index.gpu_problem.return_value = None
        self.assertIs(self.status()["gpu_runtime_downloaded"], True)  # the stand-in needs none
        self.patch(FakeModel, "gpu_runtime", new=True)
        uv = self.library.data / "uv"
        uv.write_text(f'#!/bin/sh\necho "$@" >> {self.library.data}/asked\ntest -e {self.library.data}/there\n')
        uv.chmod(0o755)
        with mock.patch.dict(os.environ, {"UV": str(uv)}):
            self.assertIs(self.status()["gpu_runtime_downloaded"], False)
            (self.library.data / "there").touch()
            self.assertIs(self.status()["gpu_runtime_downloaded"], True)
        for asked in (self.library.data / "asked").read_text().splitlines():
            self.assertRegex(asked, "^run --offline .*onnxruntime-gpu.* python -c import onnxruntime$")  # and no download

    def test_hidden_deleted_and_other_sources_never_enter(self):
        self.library.add("live", b"1 0 0 0")
        self.library.add("video", b"1 0 0 0", media_kinds=1)
        self.library.add("hidden", b"1 0 0 0", is_hidden=1)
        self.library.add("deleted", b"1 0 0 0", is_deleted=1)
        self.library.add("shared-album", b"1 0 0 0", source="icloud_shared")
        self.library.add("u1", b"1 0 0 0", source="upload")
        self.build()
        self.assertEqual(self.library.indexed(), {"live", "video"})

    def test_photos_hidden_or_deleted_later_leave_even_when_the_build_then_fails(self):
        for name in ("kept", "hidden", "deleted", "expunged"):
            self.library.add(name, b"1 0 0 0")
        self.build()
        self.library.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'hidden'")
        self.library.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'deleted'")
        self.library.sql("DELETE FROM assets WHERE asset_id = 'expunged'")
        (self.library.data / "models/fake").unlink()
        self.model.fail_download = True
        self.assertFails("download_failed", "build", "--json-progress")
        self.assertEqual(self.library.indexed(), {"kept"})

    def test_cached_image_lookup_matches_the_app(self):
        add = self.library.add
        add("by-asset-key", b"1 0 0 0", checksum="")
        add("fallback-key", b"1 0 0 0", key="icloud|fallback-key")
        add("preview-only", b"1 0 0 0", tier="preview")
        add("display-only", b"1 0 0 0", tier="display")
        add("nothing", None)
        add("both", b"0 1 0 0")
        self.library.cache_image("ck-both", "preview", b"1 0 0 0")
        add("file-gone", b"1 0 0 0")
        for path in self.library.cache.glob(f"thumbs/{chitra_index.key_hash('ck-file-gone')}*"):
            path.unlink()
        add("outside", None)
        outside = self.library.cache.parent / "outside.jpg"
        outside.write_text("1 0 0 0")
        self.library.sql("INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('ck-outside', 'thumb', '../outside.jpg')")
        self.assertEqual(self.build()["skipped_no_image"], 4)
        self.assertEqual(self.library.indexed(), {"by-asset-key", "fallback-key", "preview-only", "both"})
        self.assertEqual(self.looks_like("both"), vector("0 1 0 0"))  # its thumbnail, not its preview

    def test_a_photo_without_an_image_is_picked_up_later(self):
        self.library.add("late", None)
        self.assertEqual(self.build()["skipped_no_image"], 1)
        self.library.cache_image("ck-late", "thumb", b"1 0 0 0")
        self.assertEqual(self.build()["indexed"], 1)

    def test_an_edited_photo_is_embedded_again(self):
        self.library.add("edited", b"1 0 0 0")
        self.library.add("other", b"1 1 0 0")
        self.build()
        self.library.sql("UPDATE masters SET thumb_checksum = 'ck-2' WHERE master_id = 'm-edited'")
        self.library.cache_image("ck-2", "thumb", b"0 0 1 0")
        self.assertEqual(self.status()["pending"], 1)
        self.assertEqual(self.build()["indexed"], 1)
        self.assertEqual(self.index_sql("SELECT value FROM meta WHERE key = 'lacking'"), [("0",)])
        self.assertEqual(self.looks_like("edited"), vector("0 0 1 0"))

    def test_a_photo_with_its_own_edited_thumbnail_keeps_its_vector_until_that_is_here(self):
        self.library.add("edited", b"1 0 0 0")
        self.library.add("copy", b"1 0 0 0")
        self.library.sql("UPDATE assets SET master_id = 'm-edited' WHERE asset_id = 'copy'")
        self.build()
        self.library.sql("UPDATE assets SET edited_thumb_checksum = 'ed-1' WHERE asset_id = 'edited'")  # 027
        self.assertEqual(self.build()["indexed"], 0)
        self.assertEqual(self.looks_like("edited"), vector("1 0 0 0"))
        self.library.cache_image("ed-1", "thumb", b"0 0 1 0")
        self.assertEqual(self.build()["indexed"], 1)
        self.assertEqual([self.looks_like(asset) for asset in ("edited", "copy")], [vector("0 0 1 0"), vector("1 0 0 0")])

    def index_sql(self, statement: str, *values) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db, db:
            return db.execute(statement, values).fetchall()

    def with_text(self, word: str) -> list[str]:
        """The photos a search for this word in their text finds, as the app looks them up."""
        return [asset for asset, in self.index_sql("SELECT o.asset_id FROM ocr_text t JOIN ocr o ON o.id = t.rowid "
                                                   "WHERE ocr_text MATCH ? ORDER BY 1", word)]

    def embedded_from(self) -> dict[str, tuple[str | None, bytes]]:
        """Each photo's rendition and vector."""
        return {asset: (rendition, stored) for asset, rendition, stored in
                self.index_sql("SELECT asset_id, rendition, vector FROM embeddings")}

    def test_a_photo_embedded_from_its_preview_is_embedded_again_from_its_thumbnail(self):
        self.library.add("p", b"1 0 0 0", tier="preview")
        self.library.add("other", b"0 0 1 0", tier="preview")
        self.build()
        self.assertEqual(self.embedded_from()["p"], ("preview", vector("1 0 0 0")))
        self.assertEqual(self.status()["sharper"], 0)
        self.library.cache_image("ck-p", "thumb", b"0 1 0 0")
        status = self.status()
        self.assertEqual((status["sharper"], status["indexed"], status["pending"]), (1, 2, 0))
        code, lines = self.run_worker("build", "--json-progress")
        self.assertEqual((code, lines[0]["stage"], lines[0]["total"], lines[0]["again"]), (0, "images", 1, 1))
        done = lines[-1]
        self.assertEqual((done["sharpened"], done["indexed"], done["pending"]), (1, 0, 0))
        expected = {"p": ("thumb", vector("0 1 0 0")), "other": ("preview", vector("0 0 1 0"))}
        self.assertEqual(self.embedded_from(), expected)
        self.assertEqual(self.status()["sharper"], 0)
        self.model.embedded.clear()
        done = self.build()
        self.assertEqual((done["sharpened"], done["provider"], self.model.embedded), (0, None, []))
        self.assertEqual(self.embedded_from(), expected)

    def test_larger_thumb_lists_preview_embedded_photos_after_faces_and_videos(self):
        # #644: a photo whose faces were already looked at (whose thumbnail later left the cache before
        # a rebuild embedded it from a preview) and a preview-only video both appear in `larger thumb`.
        self.library.add("photo", b"0 1 0 0")
        self.library.cache_image("ck-photo", "preview", b"1 0 0 0")
        self.library.add("clip", b"0 0 1 0", tier="preview", media_kinds=1)
        self.build()
        # Evict photo's thumbnail and simulate a model rebuild that keeps faces and re-embeds from preview.
        for path in self.library.cache.glob("thumbs/*"):
            path.unlink()
        self.library.sql("DELETE FROM cache_entries WHERE tier = 'thumb'")
        self.index_sql("DELETE FROM embeddings")
        done = self.build()
        self.assertEqual((done["faces"]["needs_larger"], done["needs_thumbnail"]), (0, 2))
        self.assertEqual(self.status()["needs_thumbnail"], 2)
        code, lines = self.run_worker("larger", "thumb", "--json")
        self.assertEqual(code, 0)
        self.assertEqual({row["id"] for row in lines[0]}, {"photo", "clip"})
        # Once thumbnails arrive and are embedded, neither is listed or counted any more.
        self.library.cache_image("ck-photo", "thumb", b"0 1 0 0")
        self.library.cache_image("ck-clip", "thumb", b"0 0 1 0")
        done = self.build()
        self.assertEqual((done["sharpened"], done["needs_thumbnail"]), (2, 0))
        self.assertEqual(self.status()["needs_thumbnail"], 0)
        code, lines = self.run_worker("larger", "thumb", "--json")
        self.assertEqual((code, lines[0]), (0, []))

    def test_a_vector_from_a_thumbnail_outlives_it(self):
        self.library.add("p", b"0 1 0 0")
        self.library.cache_image("ck-p", "preview", b"1 0 0 0")
        self.build()
        for path in self.library.cache.glob("thumbs/*"):
            path.unlink()
        self.assertEqual(self.status()["sharper"], 0)
        self.assertEqual(self.build()["sharpened"], 0)
        self.assertEqual(self.embedded_from(), {"p": ("thumb", vector("0 1 0 0"))})

    def test_a_damaged_thumbnail_leaves_the_vector_from_the_preview(self):
        self.library.add("p", b"1 0 0 0", tier="preview")
        self.build()
        self.library.cache_image("ck-p", "thumb", b"not a picture")
        done = self.build()
        self.assertEqual((done["sharpened"], done["failed"], done["pending"]), (0, 1, 0))
        self.assertEqual(self.embedded_from(), {"p": ("preview", vector("1 0 0 0"))})

    def test_an_index_from_before_renditions_is_upgraded_in_place(self):
        self.library.add("thumb", b"0 1 0 0\nface 0 1 0 0")
        self.library.add("preview", b"0 0 1 0", tier="preview")
        self.add_text("receipt", "Total 30.66")
        self.build()
        for statement in ("ALTER TABLE embeddings RENAME TO newer",
                          "CREATE TABLE embeddings (source_id TEXT NOT NULL, asset_id TEXT NOT NULL, "
                          "image_key INTEGER NOT NULL, vector BLOB NOT NULL, PRIMARY KEY (source_id, asset_id))",
                          "INSERT INTO embeddings SELECT source_id, asset_id, image_key, vector FROM newer",
                          "DROP TABLE newer"):
            self.index_sql(statement)
        self.index_sql("UPDATE embeddings SET vector = ? WHERE asset_id = 'thumb'", vector("1 0 0 0"))
        tables = ("ocr", "ocr_text", "face_photos", "faces")
        before = [self.index_sql(f"SELECT * FROM {table}") for table in tables]
        status = self.status()  # it only reads: the old table has no such column yet
        self.assertEqual((status["index"], status["indexed"], status["pending"], status["sharper"]), ("ok", 3, 0, 2))
        done = self.build()
        self.assertEqual((done["sharpened"], done["indexed"], done["text"]["read"], done["faces"]["read"]), (2, 0, 0, 0))
        self.assertEqual(self.embedded_from(), {"thumb": ("thumb", vector("0 1 0 0")), "preview": (None, vector("0 0 1 0")),
                                                "receipt": ("thumb", vector("0 0 0 1"))})
        self.assertEqual([self.index_sql(f"SELECT * FROM {table}") for table in tables], before)
        self.assertEqual(self.build()["sharpened"], 0)

    def test_a_photo_embedded_again_is_considered_for_its_text_again(self):
        self.library.add("blurry", b"1 0 0 0", tier="preview")
        self.library.add("read", b"0 0 0 1", tier="preview")
        self.library.cache_image("icloud|read", "display", b"0 0 0 1\nTotal 30.66")
        self.build()
        self.assertEqual([photo["state"] for photo in self.text("blurry", "read")], ["waiting", "read"])
        self.library.cache_image("ck-blurry", "thumb", b"0 0 0 1\nBoarding pass")
        self.library.cache_image("ck-read", "thumb", b"1 0 0 0")  # no longer looks like it holds text
        done = self.build()
        self.assertEqual((done["sharpened"], done["text"]["read"]), (2, 1))
        self.assertEqual([(photo["state"], photo["text"]) for photo in self.text("blurry", "read")],
                         [("read", "Boarding pass"), ("read", "Total 30.66")])
        self.assertEqual((self.with_text("boarding"), self.with_text("total")), (["blurry"], ["read"]))

    def test_new_and_changed_photos_come_before_those_embedded_again(self):
        for name, taken in (("old", 1), ("again", 4), ("changed", 2)):
            self.library.add(name, b"1 0 0 0", tier="preview", capture_epoch_ms=taken)
        self.build()
        self.library.cache_image("ck-again", "thumb", b"0 1 0 0")
        self.library.sql("UPDATE masters SET thumb_checksum = 'ck-2' WHERE master_id = 'm-changed'")
        self.library.cache_image("ck-2", "thumb", b"0 0 1 0")
        self.library.add("new", b"0 0 1 0", capture_epoch_ms=3)
        done = self.build("--limit", "2")
        self.assertEqual((done["indexed"], done["sharpened"], done["pending"]), (2, 0, 0))
        self.assertEqual({name: rendition for name, (rendition, _) in self.embedded_from().items()},
                         {"old": "preview", "again": "preview", "changed": "thumb", "new": "thumb"})
        self.assertEqual(self.status()["sharper"], 1)
        self.assertEqual(self.build("--limit", "2")["sharpened"], 1)

    def test_a_build_of_some_photos_embeds_only_those(self):
        """Again from a thumbnail; and those new or edited, which have an image now (#650)."""
        for name in ("fetched", "other", "edited"):
            self.library.add(name, b"1 0 0 0", tier="preview")
        self.build()
        for name in ("fetched", "other"):
            self.library.cache_image(f"ck-{name}", "thumb", b"0 1 0 0")
        self.library.sql("UPDATE masters SET thumb_checksum = 'ck-2' WHERE master_id = 'm-edited'")
        self.library.cache_image("ck-2", "thumb", b"0 1 0 0")
        self.library.add("new", b"0 1 0 0")
        code, lines = self.run_worker("build", "--json-progress", *(f"--photo={name}" for name in ("fetched", "edited", "new")))
        self.assertEqual(code, 0, lines)
        self.assertEqual([(e["total"], e["again"]) for e in lines if e.get("stage") == "images" and e["event"] == "start"],
                         [(3, 1)])
        self.assertEqual({key: lines[-1][key] for key in ("indexed", "sharpened", "failed", "pending", "skipped_no_image")},
                         {"indexed": 2, "sharpened": 1, "failed": 0, "pending": 0, "skipped_no_image": 0})
        self.assertEqual(self.embedded_from(), {"fetched": ("thumb", vector("0 1 0 0")), "other": ("preview", vector("1 0 0 0")),
                                                "edited": ("thumb", vector("0 1 0 0")), "new": ("thumb", vector("0 1 0 0"))})
        self.assertEqual((self.status()["sharper"], self.status()["pending"]), (1, 0))  # for a build of the whole library

    def test_a_build_of_some_photos_considers_only_those_for_their_text_again(self):
        for name in ("fetched", "other"):
            self.library.add(name, b"1 0 0 0", tier="preview")
        self.build()
        for name in ("fetched", "other"):
            self.library.cache_image(f"ck-{name}", "thumb", b"0 0 0 1\nBoarding pass")
        done = self.build("--photo", "fetched")
        self.assertEqual((done["sharpened"], done["text"]["read"], done["text"]["skipped"]), (1, 1, 0))
        self.assertEqual([photo["state"] for photo in self.text("fetched", "other")], ["read", "waiting"])
        self.assertEqual(self.with_text("boarding"), ["fetched"])

    def test_a_build_of_some_photos_stopped_before_their_text_decides_on_it_when_run_again(self):
        self.library.add("fetched", b"1 0 0 0", tier="preview")
        self.build()
        self.library.cache_image("ck-fetched", "thumb", b"0 0 0 1\nBoarding pass")
        with mock.patch.object(chitra_index, "choose_for_text", side_effect=chitra_index.Cancelled):
            code, lines = self.run_worker("build", "--json-progress", "--photo", "fetched")
        self.assertEqual((code, lines[-1]["error"]["code"]), (130, "cancelled"))
        self.assertEqual(self.embedded_from()["fetched"][0], "thumb")  # that much was kept
        self.assertEqual(self.text("fetched")[0]["state"], None)
        done = self.build("--photo", "fetched")
        self.assertEqual((done["sharpened"], done["text"]["read"]), (0, 1))
        self.assertEqual(self.with_text("boarding"), ["fetched"])

    def test_a_build_of_some_photos_leaves_choosing_the_others_to_a_build_of_all(self):
        for name in ("fetched", "other"):
            self.library.add(name, b"0 0 0 1", tier="preview")
        self.build()
        self.index_sql("DELETE FROM ocr")  # as when it was stopped before the text
        self.index_sql("DELETE FROM meta WHERE key = 'ocr'")
        self.library.cache_image("ck-fetched", "thumb", b"0 0 0 1\nBoarding pass")
        self.assertEqual(self.build("--photo", "fetched")["sharpened"], 1)
        # The app goes by this row: without it a search for text says the text isn't read yet, not that no photo has it.
        self.assertEqual(self.index_sql("SELECT * FROM meta WHERE key = 'ocr'"), [])
        self.assertEqual(self.with_text("boarding"), [])
        self.assertEqual(self.build()["text"]["read"], 1)
        self.assertEqual(self.with_text("boarding"), ["fetched"])

    def test_a_build_of_some_photos_embeds_nothing_without_the_model(self):
        self.library.add("p", b"1 0 0 0", tier="preview")
        self.build()
        self.library.cache_image("ck-p", "thumb", b"0 1 0 0\nface 1 0 0 0")
        (self.library.data / "models/fake").unlink()
        self.model.fail_download = True
        self.model.embedded.clear()
        done = self.build("--photo", "p")
        self.assertEqual((done["sharpened"], done["failed"], done["provider"], done["faces"]["found"]), (0, 0, None, 1))
        self.assertEqual((self.model.embedded, self.embedded_from()), ([], {"p": ("preview", vector("1 0 0 0"))}))

    def add_mixed(self) -> None:
        """A library in which every kind of change happens twice after it was indexed: to a photo that is named to the
        next build and to one that isn't."""
        for which in ("named", "other"):
            for name in ("kept", "fetched", "hidden", "deleted", "expunged", "edited", "edited-text"):
                self.library.add(f"{which}-{name}", b"0 0 0 1\nwords of %s\nface 1 0 0 0" % name.encode(),
                                 tier="preview" if name == "fetched" else "thumb")
            self.library.sql("UPDATE assets SET edited_checksum = ? WHERE asset_id = ?", f"old-{which}", f"{which}-edited-text")
            self.library.cache_image(f"old-{which}", "display", b"0 0 0 1\nsharp\nface 0 1 0 0")
            self.library.add(f"{which}-late-edit", b"1 0 0 0")  # edited before the build, with no image of it then
            self.library.add(f"{which}-nothing", None)
        self.build()
        for which in ("named", "other"):
            self.library.sql("UPDATE masters SET thumb_checksum = ? WHERE master_id = ?", f"late-{which}", f"m-{which}-late-edit")
        self.build()
        for which in ("named", "other"):
            self.library.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id = ?", f"{which}-hidden")
            self.library.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id = ?", f"{which}-deleted")
            self.library.sql("DELETE FROM assets WHERE asset_id = ?", f"{which}-expunged")
            self.library.sql("UPDATE masters SET thumb_checksum = ? WHERE master_id = ?", f"new-{which}", f"m-{which}-edited")
            self.library.sql("UPDATE assets SET edited_checksum = 'new', has_adjustments = 1 WHERE asset_id = ?", f"{which}-edited-text")
            self.library.add(f"{which}-new", b"0 0 0 1\nwords of new\nface 0 0 1 0")
            self.library.add(f"{which}-new-nothing", None)
            for key in (f"ck-{which}-fetched", f"new-{which}", f"late-{which}"):
                self.library.cache_image(key, "thumb", b"0 0 0 1\nwords again\nface 0 1 0 0")

    def all_rows(self) -> dict[str, list[tuple]]:
        """What the index holds of each photo, its row numbers included."""
        rows = {}
        for sql in ("SELECT asset_id, 'embeddings', rowid, * FROM embeddings",
                    "SELECT o.asset_id, 'ocr', o.*, t.text FROM ocr o LEFT JOIN ocr_text t ON t.rowid = o.id",
                    "SELECT p.asset_id, 'face_photos', p.* FROM face_photos p",
                    "SELECT p.asset_id, 'faces', f.* FROM face_photos p JOIN faces f ON f.photo = p.id ORDER BY f.photo, f.n"):
            for asset, *row in self.index_sql(sql):
                rows.setdefault(asset, []).append(tuple(row))
        return rows

    def lacking(self) -> int:
        """How many photos a search says it can't find yet: Catalog::notIndexed()."""
        meta = dict(self.index_sql("SELECT key, CAST(value AS INTEGER) FROM meta WHERE key IN ('lacking', 'newest')"))
        with contextlib.closing(sqlite3.connect(self.library.catalog)) as db:
            later, = db.execute("SELECT COUNT(*) FROM assets WHERE rowid > ? AND source_id = 'icloud' AND is_deleted = 0 "
                                "AND is_hidden = 0", (meta["newest"],)).fetchone()
        return meta["lacking"] + later

    def test_a_build_of_some_photos_leaves_the_rows_of_all_others_as_they_are(self):
        self.add_mixed()
        with contextlib.closing(sqlite3.connect(self.library.catalog)) as db:
            named = [f"--photo={asset}" for asset, in db.execute("SELECT asset_id FROM assets WHERE asset_id LIKE 'named-%'")]
        named += ["--photo=named-expunged", "--photo=unknown"]
        before = self.all_rows()
        others = {asset: rows for asset, rows in before.items() if asset.startswith("other-")}
        self.assertEqual(len(others), 8)
        done = self.build(*named)
        after = self.all_rows()
        self.assertEqual({asset: rows for asset, rows in after.items() if asset.startswith("other-")}, others)
        gone = {"hidden", "deleted", "expunged"}
        self.assertEqual(done["removed"], 3)
        self.assertEqual({asset.removeprefix("named-") for asset in after if asset.startswith("named-")},
                         {"kept", "fetched", "edited", "edited-text", "late-edit", "new"})
        self.assertEqual(after["named-kept"], before["named-kept"])
        self.assertEqual(self.with_word("words"), sorted(
            [f"named-{name}" for name in ("kept", "fetched", "edited", "edited-text", "late-edit", "new")]
            + [f"other-{name}" for name in ("kept", "hidden", "deleted", "expunged", "edited")]))
        # The next build of all does the same for the others.
        self.assertEqual(self.build()["removed"], 3)
        everything = self.all_rows()
        self.assertEqual({asset.removeprefix("other-") for asset in everything if asset.startswith("other-")} & gone, set())
        self.assertEqual({asset: rows for asset, rows in everything.items() if asset.startswith("named-")},
                         {asset: rows for asset, rows in after.items() if asset.startswith("named-")})

    def test_a_build_of_some_photos_reads_no_others(self):
        for i in range(60):
            self.library.add(f"p{i}", b"0 0 0 1\nwords\nface 1 0 0 0")
        self.build()
        for i in (3, 41):
            self.library.cache_image(f"icloud|p{i}", "display", b"0 0 0 1\nsharp\nface 0 1 0 0")
        read = {name: self.patch(chitra_index, name, side_effect=getattr(chitra_index, name))
                for name in ("Photo", "Embedded", "ReadRow")}
        done = self.build("--photo", "p3", "--photo", "p41")
        self.assertEqual((done["text"]["read"], done["faces"]["read"], self.with_word("sharp")), (2, 2, ["p3", "p41"]))
        self.assertEqual({call.args[1] for call in read["Photo"].call_args_list}, {"p3", "p41"})
        self.assertEqual(read["Photo"].call_count, 2)
        self.assertLessEqual(read["Embedded"].call_count, 2 * 2)  # as the build begins, and to count what is left
        self.assertLessEqual(read["ReadRow"].call_count, 2 * 9)  # each stage reads them again

    def test_a_build_of_some_photos_does_no_more_work_in_a_larger_library(self):
        names = [f"p{i}" for i in range(6)]
        for name in names:
            self.library.add(name, b"1 0 0 0")
        self.build()
        connect = sqlite3.connect

        def steps_of_a_batch(key: str) -> int:
            """How many instructions SQLite runs for it, in the catalog and in the index."""
            steps = 0

            def step() -> None:
                nonlocal steps
                steps += 1

            def connect_and_count(*args, **options):
                db = connect(*args, **options)
                db.set_progress_handler(step, 1)
                return db

            for name in names[2:4]:  # every stage has work
                self.edit(name, f"{key}-{name}", b"0 0 0 1\nwords\nface 1 0 0 0")
            with mock.patch.object(sqlite3, "connect", connect_and_count):
                done = self.build(*(f"--photo={name}" for name in names[2:4]))
            self.assertEqual((done["indexed"], done["text"]["read"], done["faces"]["read"]), (2, 2, 2))
            return steps

        steps_of_a_batch("first")  # after it, both batches find text and faces to remove
        small = steps_of_a_batch("small")
        many = "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 5000) INSERT INTO "
        self.library.sql(many + "assets (source_id, asset_id, master_id) SELECT 'icloud', 'q' || i, 'q' || i FROM n")
        self.index_sql(many + "embeddings (source_id, asset_id, image_key, vector) SELECT 'icloud', 'q' || i, 0, x'00' FROM n")
        self.index_sql(many + "ocr (source_id, asset_id, state, image_key, rule) SELECT 'icloud', 'q' || i, 'skipped', 0, '' FROM n")
        self.index_sql(many + "face_photos (source_id, asset_id, state, image_key, model) SELECT 'icloud', 'q' || i, 'read', 0, '' FROM n")
        self.index_sql(many + "lacking SELECT 'icloud', 'q' || i FROM n")
        self.index_sql("UPDATE meta SET value = ? WHERE key = 'newest'", 5000 + len(names))
        self.assertLess(steps_of_a_batch("large"), small + 1000)  # one for each photo would be 5,000

    def test_photos_named_come_in_the_order_of_all(self):
        for i, taken in enumerate([5, 7, 5, 1, 7, 5, 9]):
            self.library.add(f"p{(i * 3) % 7}", b"1 0 0 0", capture_epoch_ms=taken)
        self.library.add("hidden", None, is_hidden=1)
        photos = chitra_index.live_photos(self.library.catalog)
        self.assertEqual([p.asset_id for p in photos], ["p4", "p3", "p5", "p0", "p1", "p6", "p2"])
        for some in (photos, photos[1:6], photos[::2]):
            named = {p.asset_id for p in some} | {"hidden", "unknown"}
            self.assertEqual(chitra_index.live_photos_since(self.library.catalog, named, None)[0], some)

    def test_a_search_says_how_many_photos_it_lacks_after_a_build_of_some(self):
        self.add_mixed()
        # A photo hidden or deleted since it was counted goes on counting (docs/architecture.md); here none was lacking.
        def expected() -> int:
            status = self.status()
            return status["pending"] + status["no_image"]
        # All but those edited since the last build: only their vector, of the old picture, is known to be there.
        self.assertEqual(self.lacking(), expected() - 2)
        for name in ("new", "edited", "late-edit", "nothing", "fetched"):
            with self.subTest(name):
                self.build("--photo", f"named-{name}")
                self.assertEqual(self.lacking(), expected() - (2 if name == "new" else 1))
        self.library.sql("UPDATE masters SET thumb_checksum = 'newer' WHERE master_id = 'm-named-new'")
        self.build("--photo", "named-new")  # edited again, and no image of it yet
        self.assertEqual(self.lacking(), expected() - 1)
        self.build("--photo", "named-new")  # not counted twice
        self.assertEqual(self.lacking(), expected() - 1)
        self.build()
        self.assertEqual(self.lacking(), expected())

    def edit(self, name: str, key: str, image: bytes | None = None) -> None:
        self.library.sql("UPDATE masters SET thumb_checksum = ? WHERE master_id = ?", key, f"m-{name}")
        if image:
            self.library.sql("DELETE FROM cache_entries WHERE cache_key = ?", key)
            self.library.cache_image(key, "thumb", image)

    def test_a_photo_a_build_was_stopped_at_is_not_taken_off_the_count_twice(self):
        self.library.add("p", b"1 0 0 0")
        with mock.patch.object(chitra_index, "choose_for_text", side_effect=chitra_index.Cancelled):
            self.run_worker("build", "--json-progress")  # its vector is written, and nothing about its text or faces
        self.assertEqual(self.lacking(), 0)
        self.edit("p", "ck-2", b"0 1 0 0")
        self.assertEqual(self.build("--photo", "p")["indexed"], 1)
        self.assertEqual(self.lacking(), 0)

    def test_a_photo_edited_again_before_it_is_embedded_counts_once(self):
        self.library.add("p", b"1 0 0 0", media_kinds=chitra_index.SCREENSHOT)
        self.build()
        self.edit("p", "ck-2")  # no image of it yet
        self.build()  # as a screenshot its text is waited for all the same
        self.assertEqual(self.lacking(), 1)
        self.edit("p", "ck-3")
        for _ in range(2):
            self.build("--photo", "p")
            self.assertEqual(self.lacking(), 1)
        self.library.cache_image("ck-3", "thumb", b"0 1 0 0")
        self.assertEqual(self.build("--photo", "p")["indexed"], 1)
        self.assertEqual(self.lacking(), 0)
        self.edit("p", "ck-2")
        self.build("--photo", "p")
        self.edit("p", "ck-3")  # back to the picture its vector is of
        self.assertEqual(self.build("--photo", "p")["indexed"], 0)
        self.assertEqual(self.lacking(), 0)

    def test_a_photo_hidden_as_all_were_counted_counts_once_it_is_named(self):
        for name in ("p", "q"):
            self.library.add(name, None)
        self.library.sql("UPDATE assets SET is_hidden = 1")
        self.build()
        self.library.sql("UPDATE assets SET is_hidden = 0")
        self.library.cache_image("ck-p", "thumb", b"1 0 0 0")
        self.assertEqual(self.build("--photo", "p")["indexed"], 1)
        self.assertEqual(self.lacking(), 0)
        self.build("--photo", "q")
        self.assertEqual(self.lacking(), 1)
        self.library.sql("UPDATE assets SET is_hidden = 1")
        self.build("--photo", "q")
        self.assertEqual(self.lacking(), 0)

    def test_the_count_of_photos_lacking_stays_right_whatever_happens(self):
        """Random changes, builds of some and of all, some of them stopped, against a count of everything."""
        def lack() -> set[str]:
            with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db:
                known = chitra_index.embedded_rows(db)
            return {p.asset_id for p in chitra_index.live_photos(self.library.catalog)
                    if not chitra_index.embedded(known.get(p.id), p)}

        def newest() -> int:
            return self.index_sql("SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'newest'")[0][0]

        def came_since(rowid: int) -> set[str]:
            with contextlib.closing(sqlite3.connect(self.library.catalog)) as db:
                return {asset for asset, in db.execute("SELECT asset_id FROM assets WHERE rowid > ?", (rowid,))}

        def embed_once(images, some: list) -> list[bytes]:
            if images.batches:
                raise chitra_index.Cancelled
            return embed(images, some)

        embed = FakeImages.embed
        stops = {"counted": "embed_photos", "embedded": "choose_for_text", "text": "read_text", "faces": "read_faces"}
        stopped = {stop: partial(mock.patch.object, chitra_index, name, side_effect=chitra_index.Cancelled)
                   for stop, name in stops.items()}
        stopped |= {"one embedded": partial(mock.patch.object, FakeImages, "embed", embed_once), None: contextlib.nullcontext}
        self.library.add("p0", None)
        self.build()
        rng, names, counted, seen = random.Random(822), ["p0"], {"p0"}, Counter()
        for step in range(400):
            what = rng.choice(["add", "edit", "edit", "edit", "image", "show", "show", "some", "some", "some", "some", "all"])
            name = rng.choice(names)
            if what == "add" and len(names) < 12:
                names.append(f"p{len(names)}")
                self.library.add(names[-1], rng.choice([None, b"0 0 0 1\nwords\nface 1 0 0 0"]))
            elif what == "edit":  # also back to an earlier picture
                self.edit(name, f"{name}-{rng.randrange(3)}", rng.choice([None, b"0 1 0 0\nface 1 0 0 0", b"0 0 0 1\nwords"]))
            elif what == "image":
                self.library.sql("DELETE FROM cache_entries WHERE cache_key LIKE ?", f"%{name}%")
            elif what == "show":
                column = rng.choice(["is_hidden", "is_deleted"])
                self.library.sql(f"UPDATE assets SET {column} = 1 - {column} WHERE asset_id = ?", name)
            elif what in ("some", "all"):
                named = {*rng.sample(names, min(len(names), rng.randint(1, 4))), "unknown"} if what == "some" else set()
                looked = named | came_since(newest()) if named else {*names}
                stop = rng.choice([None, *stopped])
                with stopped[stop]():
                    code, _ = self.run_worker("build", "--json-progress", "--batch", str(rng.randint(1, 3)),
                                              *(f"--photo={each}" for each in sorted(named)))
                self.assertIn(code, (0, 130))
                # A build of some looks at those named and those that are new. The others count as when last looked at.
                counted = (counted - looked) | (lack() & looked)
                seen[what, code] += 1
                self.assertEqual(self.lacking(), len(counted), (step, what, named, stop))
        self.assertGreater(min(seen[what, code] for what in ("some", "all") for code in (0, 130)), 5, seen)

    def test_a_build_of_some_photos_killed_midway_loses_nothing_and_goes_on(self):
        self.library.add("other", b"0 0 0 1\nwords")
        self.build()
        names = [f"p{i}" for i in range(6)]
        for name in names:
            self.library.add(name, b"0 0 0 1\nwords\nface 1 0 0 0")
        before = self.all_rows()["other"]
        named = [f"--photo={name}" for name in names]
        for stage, left in (("KILL_AFTER", 4), ("KILL_AFTER_TEXTS", 0), ("KILL_AFTER_FACES", 0)):
            for signum, code in ((signal.SIGKILL, -signal.SIGKILL), (signal.SIGTERM, 130)):
                with self.subTest(stage=stage, signal=signum.name):
                    run = subprocess.run([sys.executable, Path(__file__).with_name("index_worker.py"), "build", *named,
                                          *self.library.args], capture_output=True, text=True, timeout=60,
                                         env={**os.environ, stage: f"{int(signum)}:1"})
                    self.assertEqual(run.returncode, code, run.stderr)
                    self.assertEqual(self.all_rows()["other"], before)
                    if stage != "KILL_AFTER":
                        self.assertEqual(self.lacking(), left)
                    self.assertEqual(self.lacking(), self.status()["pending"])
        done = self.build(*named)
        self.assertEqual((done["indexed"], done["text"]["read"], done["faces"]["read"]), (0, 0, 4))
        self.assertEqual((self.with_word("words"), self.lacking()), (["other", *names], 0))
        self.assertEqual({len(self.all_rows()[name]) for name in names}, {4})

    def test_an_index_that_does_not_know_which_photos_it_counted_says_nothing_until_a_build_of_all(self):
        for name in ("a", "b"):
            self.library.add(name, None)
        self.build()
        self.index_sql("DROP TABLE lacking")  # as before #822
        self.build("--photo", "a")
        self.assertEqual(self.index_sql("SELECT * FROM meta WHERE key IN ('lacking', 'newest')"), [])
        self.build()
        self.assertEqual(self.lacking(), 2)

    def test_another_models_index_does_not_say_how_many_it_lacks_until_a_build_of_all(self):
        for name in ("a", "b"):
            self.library.add(name, b"1 0 0 0")
        self.build()
        self.model.revision = "2"
        self.build("--photo", "a")
        self.assertEqual(self.index_sql("SELECT * FROM meta WHERE key IN ('lacking', 'newest')"), [])
        self.build()
        self.assertEqual(self.lacking(), 0)

    def test_a_photo_embedded_again_keeps_its_row(self):
        def rows() -> dict[str, int]:
            return dict(self.index_sql("SELECT asset_id, rowid FROM embeddings"))

        for name in ("a", "b", "c"):
            self.library.add(name, b"1 0 0 0", tier="preview")
        self.build()
        before = rows()
        first = min(before, key=before.get)
        self.library.cache_image(f"ck-{first}", "thumb", b"0 1 0 0")
        self.assertEqual(self.build()["sharpened"], 1)
        self.assertEqual(rows(), before)
        self.library.sql("UPDATE masters SET thumb_checksum = 'ck-2' WHERE master_id = ?", f"m-{first}")
        self.library.cache_image("ck-2", "thumb", b"0 0 1 0")
        self.assertEqual(self.build()["indexed"], 1)  # edited
        self.assertEqual((rows(), self.embedded_from()[first]), (before, ("thumb", vector("0 0 1 0"))))

    def test_a_damaged_image_is_counted_and_the_rest_indexed(self):
        self.library.add("damaged", b"not a picture")
        self.library.add("fine", b"1 0 0 0")
        done = self.build()
        self.assertEqual((done["indexed"], done["failed"], done["pending"]), (1, 1, 1))

    def test_killed_or_stopped_build_keeps_its_batches_and_resumes(self):
        for i in range(8):
            self.library.add(f"p{i}", b"1 0 0 %d" % i)
        expected = {signal.SIGKILL: -signal.SIGKILL, signal.SIGTERM: 130, signal.SIGINT: 130}
        for kept, (signum, code) in enumerate(expected.items(), start=1):
            with self.subTest(signal=signum.name):
                run = subprocess.run([sys.executable, Path(__file__).with_name("index_worker.py"), "build",
                                      "--json-progress", *self.library.args], capture_output=True, text=True,
                                     env={**os.environ, "KILL_AFTER": f"{int(signum)}:1"}, timeout=60)
                self.assertEqual(run.returncode, code, run.stderr)
                if signum != signal.SIGKILL:
                    self.assertEqual(json.loads(run.stdout.splitlines()[-1])["error"]["code"], "cancelled")
                self.assertEqual(len(self.library.indexed()), 2 * kept)
                self.assertEqual(self.status()["pending"], 8 - 2 * kept)
                self.assertEqual(self.index_sql("SELECT value FROM meta WHERE key = 'lacking'"), [(str(8 - 2 * kept),)])  # what a search says
        self.assertEqual(self.build()["indexed"], 2)
        self.assertEqual(self.library.indexed(), {f"p{i}" for i in range(8)})

    def test_a_photo_that_comes_as_the_build_reads_the_catalog_is_counted_once(self):
        self.library.sql("PRAGMA journal_mode = WAL")  # as the app's
        self.library.add("old", b"1 0 0 0")
        self.library.add("shared", None, source="icloud_shared")
        connect, added = sqlite3.connect, []

        def connect_and_watch(path, **options):
            db = connect(path, **options)

            def before(statement: str) -> None:
                if "LEFT JOIN cache_entries" in statement and not added:
                    added.append("new")
                    self.library.add("new", None)

            if options.get("uri"):
                db.set_trace_callback(before)
            return db

        with mock.patch.object(sqlite3, "connect", connect_and_watch):
            self.build()
        self.assertEqual(added, ["new"])
        meta = dict(self.index_sql("SELECT key, value FROM meta"))
        with contextlib.closing(connect(self.library.catalog)) as db:
            later, = db.execute("SELECT COUNT(*) FROM assets WHERE rowid > ?", (int(meta["newest"]),)).fetchone()
        self.assertEqual((int(meta["lacking"]), later), (0, 1))  # what a search looks through: no Shared Album photo

    def test_second_build_says_so_and_changes_nothing(self):
        self.library.add("p", b"1 0 0 0")
        with chitra_index.take_lock(self.library.data):
            self.assertFails("locked", "build", "--json-progress")
            self.assertFalse((self.library.data / "index.db").exists())
        self.build()

    def test_status_counts(self):
        self.library.add("a", b"1 0 0 0", capture_epoch_ms=2)
        self.library.add("b", b"1 0 0 0", capture_epoch_ms=1)
        self.library.add("c", None)
        before = self.status()
        self.assertEqual({k: before[k] for k in ("index", "indexed", "pending", "no_image", "index_bytes", "model_downloaded", "missing_bytes")},
                         {"index": "missing", "indexed": 0, "pending": 2, "no_image": 1, "index_bytes": 0, "model_downloaded": False,
                          "missing_bytes": {"model": 700, "face_model": 30}})
        self.assertFalse((self.library.data / "index.db").exists())
        self.build("--limit", "1")
        after = self.status()
        self.assertEqual((after["index"], after["indexed"], after["pending"], after["no_image"], after["model_downloaded"]),
                         ("ok", 1, 1, 1, True))
        self.assertGreater(after["index_bytes"], 0)
        self.assertEqual(after["missing_bytes"], {"model": 0, "face_model": 0})

    def test_missing_bytes_are_those_of_the_files_not_downloaded(self):
        files = tuple(chitra_index.ModelFile(name, size, "") for name, size in (("a", 5), ("b", 7), ("c", 11)))
        model = chitra_index.HubModel()
        model.name, model.revision, model.files = "m", "r", files
        self.assertEqual(model.missing_bytes(self.library.data), 23)
        folder = model.path(self.library.data, files[0]).parent
        folder.mkdir(parents=True)
        (folder / "a").write_bytes(b"12345")
        (folder / "b").write_bytes(b"1")  # not all of it
        self.assertEqual(model.missing_bytes(self.library.data), 18)
        self.assertFalse(model.downloaded(self.library.data))
        self.assertEqual(sum(f.size for part in chitra_index.Faces.parts for f in part.files),
                         chitra_index.Faces().missing_bytes(self.library.data))

    def test_errors_have_their_own_codes(self):
        self.library.add("p", b"1 0 0 0")
        self.assertFails("index_missing", "text", "--json", "p")
        self.build()
        self.assertFails("usage", "text", "--json")
        self.assertFails("usage", "query", "--json")  # the app's own work now
        self.assertFails("usage", "build", "--json-progress", "--limit", "0")
        (self.library.data / "models/fake").unlink()
        self.assertFails("model_missing", "embed", "--json", "--text", "1 0 0 0")
        self.library.catalog.rename(self.library.data / "elsewhere.db")
        self.assertFails("catalog_unavailable", "build", "--json-progress")
        self.assertFails("catalog_unavailable", "status", "--json")
        self.assertFalse(self.library.catalog.exists())
        self.assertEqual(len(set(chitra_index.EXIT.values())), len(chitra_index.EXIT))

    def test_an_index_of_another_version_or_not_an_index_is_rebuilt(self):
        self.add_text("p", "words")
        self.build()
        for spoil in ("format_version", "dtype", "not a database"):
            with self.subTest(spoil):
                if spoil == "not a database":
                    (self.library.data / "index.db").write_bytes(b"garbage" * 1000)
                else:
                    self.index("UPDATE meta SET value = 'other' WHERE key = ?", spoil)
                self.assertFails("index_mismatch", "text", "--json", "p")
                self.assertEqual((self.status()["index"], self.status()["pending"]), ("mismatch", 1))
                self.ocr.read.clear()
                self.assertEqual(self.build()["indexed"], 1)
                self.assertEqual((self.library.indexed(), self.ocr.read), ({"p"}, ["words"]))

    def built_with_another_model(self) -> None:
        """Text, a face and a photo with neither, and since then an update with another model, not downloaded yet."""
        self.add_text("receipt", "words")
        self.library.add("ana", b"1 0 0 0\nface 1 0 0 0")
        self.library.add("beach", b"0 1 0 0")
        self.build()
        self.model.name, self.model.revision = "fake-2", "2"
        (self.library.data / "models/fake").unlink()
        for made in (self.model.embedded, self.ocr.read, self.faces.looked_at):
            made.clear()

    def test_another_model_makes_the_vectors_again_and_keeps_text_and_faces(self):
        self.built_with_another_model()
        self.assertFails("index_mismatch", "text", "--json", "receipt")
        self.assertEqual((self.status()["index"], self.status()["pending"]), ("mismatch", 3))
        # Text and people can be searched before the model is here, also when it can't be downloaded.
        self.model.fail_download = True
        self.assertFails("download_failed", "build", "--json-progress")
        self.assertEqual((self.library.indexed(), self.with_word("words"), self.with_face(b"face 1 0 0 0")),
                         (set(), ["receipt"], ["ana"]))
        self.assertEqual(dict(self.index("SELECT key, value FROM meta WHERE key IN ('model', 'revision', 'dim')")),
                         {"model": "fake-2", "revision": "2", "dim": "4"})
        status = self.status()
        self.assertEqual((status["index"], status["pending"], status["text"]["read"], status["faces"]["read"]), ("ok", 3, 1, 3))
        self.model.fail_download = False
        self.assertEqual(self.build()["indexed"], 3)
        self.assertEqual((len(self.model.embedded), self.ocr.read, self.faces.looked_at), (3, [], []))
        self.assertEqual((self.with_word("words"), self.with_face(b"face 1 0 0 0")), (["receipt"], ["ana"]))
        self.assertEqual(self.build()["indexed"], 0)

    def test_a_build_of_some_photos_after_another_model_keeps_text_and_faces(self):
        self.built_with_another_model()
        self.build("--photo", "receipt")
        self.assertEqual((self.library.indexed(), self.with_word("words"), self.with_face(b"face 1 0 0 0")),
                         (set(), ["receipt"], ["ana"]))
        self.assertFalse(self.model.downloaded(self.library.data / "models"))
        self.assertEqual(self.build()["indexed"], 3)

    def test_a_build_killed_after_another_model_goes_on(self):
        self.built_with_another_model()
        self.model.name, self.model.revision = FakeModel.name, FakeModel.revision
        self.index("UPDATE meta SET value = 'older' WHERE key = 'model'")
        run = subprocess.run([sys.executable, Path(__file__).with_name("index_worker.py"), "build", "--json-progress",
                              *self.library.args], capture_output=True, text=True,
                             env={**os.environ, "KILL_AFTER": f"{int(signal.SIGKILL)}:1"}, timeout=60)
        self.assertEqual(run.returncode, -signal.SIGKILL, run.stderr)
        self.assertEqual((len(self.library.indexed()), self.with_word("words")), (2, ["receipt"]))
        self.assertEqual(self.build()["indexed"], 1)  # not those of before the kill again
        self.assertEqual((self.ocr.read, self.faces.looked_at), ([], []))

    def test_the_files_of_a_retired_model_go_once_the_new_one_is_here(self):
        self.library.add("p", b"1 0 0 0")
        models = self.library.data / "models"
        [retired] = chitra_index.RETIRED_MODELS
        for name in (retired, "someone-elses"):
            (models / name / "revision").mkdir(parents=True)
            (models / name / "revision/model.onnx").write_bytes(b"weights")
        self.model.fail_download = True
        self.assertFails("download_failed", "build", "--json-progress")
        self.assertTrue((models / retired / "revision/model.onnx").exists())
        self.model.fail_download = False
        self.build()
        self.assertFalse((models / retired).exists())
        self.assertTrue((models / "someone-elses/revision/model.onnx").exists())
        self.assertNotIn(chitra_index.Siglip2.name, chitra_index.RETIRED_MODELS)

    def add_text(self, asset: str, text: str, **columns) -> None:
        """A photo that looks like it holds text, and does."""
        self.library.add(asset, b"0 0 0 1\n" + text.encode(), **columns)

    def text(self, *ids: str) -> list[dict]:
        code, lines = self.run_worker("text", "--json", *ids)
        self.assertEqual(code, 0, lines)
        return lines[0]

    def test_every_photo_is_read_and_a_larger_image_wanted_where_text_is_likely(self):
        self.add_text("receipt", "GREEN MARKET\nTotal 30.66")
        self.library.add("beach", b"1 0 0 0\nhidden in the sand")
        self.library.add("screenshot", b"1 0 0 0\nBoarding at gate B17", media_kinds=1 << 7)
        self.add_text("hidden", "Total", is_hidden=1)
        done = self.build()
        self.assertEqual({k: done["text"][k] for k in ("read", "failed", "skipped", "waiting")},
                         {"read": 3, "failed": 0, "skipped": 0, "waiting": 0})
        self.assertEqual(self.with_word("total"), ["receipt"])
        self.assertEqual(self.with_word("gate"), ["screenshot"])
        self.assertEqual(self.with_word("sand"), ["beach"])
        self.assertEqual([(t["state"], t["rendition"]) for t in self.text("beach", "receipt")], [("read", "thumb"), ("read", "thumb")])
        self.assertEqual(self.index("SELECT asset_id FROM ocr WHERE state = 'skipped'"), [("beach",)])  # its larger image isn't wanted
        self.assertEqual(sorted(self.larger("medium")), ["receipt", "screenshot"])
        self.assertEqual(self.status()["text"],
                         {"read": 3, "skipped": 0, "failed": 0, "waiting": 0, "needs_larger": 0, "no_image": 0, "others": 0,
                          "thumbnail_only": 2, "larger_here": 0})

    def test_the_whole_text(self):
        text = "\n".join(f"line {i} of the letter" for i in range(20)) + "\nYours sincerely\nMarta"
        self.add_text("letter", text)
        self.build()
        self.assertEqual(self.text("icloud:letter", "letter", "unknown"), [
            {"source": "icloud", "id": "letter", "state": "read", "rendition": "thumb", "width": len(text), "height": 1,
             "text": text}] * 2 + [{"source": "icloud", "id": "unknown", "state": None, "rendition": None, "width": None,
                                    "height": None, "text": None}])

    def test_only_new_and_edited_photos_are_read_again(self):
        self.add_text("a", "first")
        self.add_text("b", "second")
        self.build()
        self.add_text("c", "third")
        self.library.sql("UPDATE masters SET thumb_checksum = 'ck-2' WHERE master_id = 'm-a'")
        self.library.cache_image("ck-2", "thumb", b"0 0 0 1\nedited")
        self.assertEqual(self.status()["text"]["waiting"], 2)
        self.ocr.read.clear()
        self.build()
        self.assertEqual(sorted(self.ocr.read), ["edited", "third"])
        self.assertEqual((self.with_word("first"), self.with_word("edited")), ([], ["a"]))
        self.ocr.read.clear()
        self.build()
        self.assertEqual(self.ocr.read, [])

    def test_an_edited_photo_is_not_judged_by_how_it_looked_before(self):
        self.library.add("p", b"1 0 0 0")
        self.build()
        self.library.sql("UPDATE masters SET thumb_checksum = 'ck-2' WHERE master_id = 'm-p'")
        self.build()  # its new image isn't cached yet, so only the old vector is there
        self.library.cache_image("ck-2", "thumb", b"0 0 0 1\nnow a receipt")
        self.build()
        self.assertEqual(self.with_word("receipt"), ["p"])

    def test_a_medium_size_is_preferred_and_replaces_a_thumbnail(self):
        self.add_text("opened", "blurry")
        self.library.cache_image("icloud|opened", "display", b"0 0 0 1\nsharp")
        self.add_text("later", "blurry")
        self.library.add("preview", b"0 0 0 1\ntiny", tier="preview")
        self.assertEqual(self.build()["text"]["waiting"], 1)  # a preview is too small to read
        self.assertEqual([t["rendition"] for t in self.text("opened", "later", "preview")], ["medium", "thumb", None])
        self.assertEqual(self.larger("medium"), ["preview", "later"])
        self.library.sql("UPDATE assets SET edited_checksum = 'ed' WHERE asset_id = 'later'")
        self.library.cache_image("ed", "display", b"0 0 0 1\nsharp too")
        self.build()
        self.assertEqual([t["text"] for t in self.text("opened", "later")], ["sharp", "sharp too"])
        self.assertEqual(self.with_word("blurry"), [])
        self.assertEqual(self.larger("medium"), ["preview"])
        # The medium size leaves the cache first: what was read from it stays.
        self.library.sql("DELETE FROM cache_entries WHERE tier = 'display'")
        self.ocr.read.clear()
        self.build()
        self.assertEqual(self.ocr.read, [])

    def test_text_of_hidden_and_deleted_photos_leaves(self):
        for name in ("kept", "hidden", "deleted"):
            self.add_text(name, "secret")
        self.build()
        self.library.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'hidden'")
        self.library.sql("DELETE FROM assets WHERE asset_id = 'deleted'")
        self.build()
        self.assertEqual(self.with_word("secret"), ["kept"])
        self.assertIsNone(self.text("hidden")[0]["text"])

    def test_a_new_rule_decides_on_the_photos_not_read_and_a_new_model_reads_all_again(self):
        self.add_text("text", "words", capture_epoch_ms=3)
        self.library.add("art", b"0 0 1 0\nsignature", capture_epoch_ms=2)
        self.library.add("beach", b"1 0 0 0\nsand", capture_epoch_ms=1)
        self.build()
        self.model.text_prompts = ("0 0 1 0",)
        self.assertEqual((self.status()["text"]["read"], self.status()["text"]["waiting"]), (1, 2))
        self.model.embedded.clear()
        self.ocr.read.clear()
        text = self.build()["text"]
        self.assertEqual((text["read"], self.ocr.read), (1, ["signature"]))  # chosen now, so read again; the beach isn't
        self.assertEqual((self.with_word("words"), self.with_word("signature")), (["text"], ["art"]))
        self.assertEqual((self.status()["text"]["read"], self.status()["text"]["waiting"]), (3, 0))  # decided for good
        self.library.cache_image("icloud|text", "display", b"0 0 0 1\nmore words")  # what was read can still be improved
        self.build()
        self.assertEqual(self.text("text")[0]["text"], "more words")
        self.ocr.name, self.ocr.read = "better-ocr", []
        self.assertEqual(self.status()["text"]["waiting"], 3)
        self.build()
        self.assertEqual((self.ocr.read, self.model.embedded), (["more words", "signature", "sand"], []))
        # Another revision of the same model has other vectors: the photos not read are decided on again.
        self.model.revision, self.ocr.read = "2", []
        (self.library.cache / f"thumbs/{chitra_index.key_hash('ck-beach')}.jpg").write_bytes(b"0 0 1 0\nsand")
        self.assertEqual(self.build()["indexed"], 3)
        self.assertEqual((self.ocr.read, self.with_word("sand")), (["sand"], ["beach"]))

    def test_an_index_without_text_gets_it_without_embedding_again(self):
        self.add_text("p", "words")
        self.build()
        with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db:
            db.execute("DROP TABLE ocr")
            db.execute("DROP TABLE ocr_text")
            db.execute("DELETE FROM meta WHERE key = 'ocr'")
            db.commit()
        self.assertFails("ocr_missing", "text", "--json", "p")
        self.assertEqual((self.status()["index"], self.status()["text"]["waiting"]), ("ok", 1))
        self.model.embedded.clear()
        self.build()
        self.assertEqual((self.with_word("words"), self.model.embedded), (["p"], []))

    def test_a_damaged_image_is_tried_once(self):
        self.add_text("damaged", "damaged")
        self.add_text("fine", "fine")
        text = self.build()["text"]
        self.assertEqual((text["read"], text["failed"]), (1, 1))
        self.assertEqual(self.text("damaged")[0]["state"], "failed")
        self.assertEqual(self.build()["text"]["failed"], 0)

    def test_no_text_anywhere_is_an_answer(self):
        self.build()
        self.assertEqual((self.with_word("words"), self.text("p")[0]["state"]), ([], None))
        self.library.add("art", b"1 0 0 0")
        self.build()
        self.assertEqual(self.with_word("words"), [])

    def test_text_tables_of_another_shape_are_replaced(self):
        self.add_text("p", "words")
        self.build()
        with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db:
            db.execute("ALTER TABLE ocr DROP COLUMN bad_medium")
        self.model.embedded.clear()
        self.build()
        self.assertEqual((self.with_word("words"), self.model.embedded), (["p"], []))

    def test_a_photo_that_fails_while_reading_neither_stops_the_build_nor_counts_as_damaged(self):
        """With the real reader, whose engine fails as onnxruntime does when memory runs out."""
        for name in ("a", "unlucky", "z"):
            self.add_text(name, name)
        modules = types.ModuleType("rapidocr")
        modules.ONNXRuntimeError = type("ONNXRuntimeError", (Exception,), {})
        names = ["rapidocr", "rapidocr.inference_engine", "rapidocr.inference_engine.onnxruntime",
                 "rapidocr.inference_engine.onnxruntime.main"]
        failing = ["unlucky"]

        def engine(image):
            if image in failing:
                raise modules.ONNXRuntimeError("Failed to allocate memory")
            return mock.Mock(txts=(image,))

        def reader(use_gpu):
            real = object.__new__(chitra_index.TextReader)
            real.provider, real.warning, real.engine = "cpu", "", engine
            real.load, real.size = FakeReader(self.ocr, "").load, FakeReader(self.ocr, "").size
            return real

        self.ocr.reader = reader
        with mock.patch.dict(sys.modules, dict.fromkeys(names, modules)):
            text = self.build()["text"]
            self.assertEqual((text["read"], text["failed"], text["waiting"]), (2, 1, 1))
            self.assertEqual(self.text("unlucky")[0]["state"], "waiting")
            failing.clear()
            self.assertEqual(self.build()["text"]["read"], 1)
        self.assertEqual(self.with_word("unlucky"), ["unlucky"])

    def test_reading_on_the_gpu_gives_its_memory_back_after_each_run(self):
        """Every width of a line asks for blocks of another size; kept, they fill the GPU's limit (#551)."""
        runs = []

        class Ort:  # RapidOCR's and onnxruntime's part in it
            class RunOptions(dict):
                add_run_config_entry = dict.__setitem__

            def __init__(self, provider: str):
                self.provider = provider

            def get_providers(self):
                return [self.provider]

            def run(self, outputs, inputs, run_options=None):
                runs.append(run_options)

        providers = ["CUDAExecutionProvider"] * 3

        def engine(params):
            engine = mock.Mock(side_effect=lambda image: [part.session.session.run(None, {}) for part in parts])
            parts = [mock.Mock(session=mock.Mock(session=Ort(provider))) for provider in providers]
            engine.text_det = parts[0]
            engine._load_det_model.return_value, engine._load_cls_model.return_value, engine._load_rec_model.return_value = parts
            return engine

        onnxruntime = mock.Mock(RunOptions=Ort.RunOptions)
        rapidocr = mock.Mock(RapidOCR=engine, __file__="/nowhere/__init__.py")
        inside = "rapidocr.inference_engine.onnxruntime.main"  # with an import of each package it is in
        modules = {name: rapidocr for name in ("rapidocr", "rapidocr.inference_engine", "rapidocr.inference_engine.onnxruntime", inside)}
        with mock.patch.dict(sys.modules, modules, numpy=mock.Mock(), onnxruntime=onnxruntime):
            reader = chitra_index.TextReader({}, True)
            self.assertEqual((reader.provider, reader.warning), ("cuda", ""))
            reader.engine("a photo")
            self.assertEqual(runs, [{"memory.enable_memory_arena_shrinkage": "gpu:0"}] * 6)
            for i in range(3):  # onnxruntime falls back without an error, each model by itself
                with self.subTest(model=i):
                    providers[:] = ["CPUExecutionProvider" if n == i else "CUDAExecutionProvider" for n in range(3)]
                    self.assertEqual(chitra_index.TextReader({}, True).provider, "cpu")

    def test_a_build_says_how_many_photos_it_looks_at_again(self):
        self.add_text("new", "word")
        for i in range(2):
            self.add_text(f"p{i}", "blurry\nface 1 0 0 0")

        def again() -> list:
            lines = self.run_worker("build", "--json-progress")[1]
            return [(e["stage"], e["total"], e["again"]) for e in lines if e["event"] == "start" and e["stage"] != "images"]

        self.assertEqual(again(), [("text", 3, 0), ("faces", 3, 0)])
        self.library.cache_image("icloud|p0", "display", b"0 0 0 1\nsharp")
        self.add_text("newer", "word")
        self.assertEqual(again(), [("text", 2, 1), ("faces", 2, 1)])
        self.ocr.name = "newer-ocr"  # its photos wait, as in status
        self.assertEqual(again(), [("text", 4, 0)])

    def test_few_images_are_decoded_ahead(self):
        for i in range(12):
            self.add_text(f"p{i}", f"word{i}")
        loaded, ahead, load, read = [], [], FakeReader.load, FakeReader.read

        def slow(reader, image):  # long enough for every image that may be decoded ahead to be
            time.sleep(0.05)
            ahead.append(len(loaded) - len(reader.ocr.read))
            return read(reader, image)

        self.patch(FakeReader, "load", autospec=True, side_effect=lambda r, path: loaded.append(path) or load(r, path))
        self.patch(FakeReader, "read", autospec=True, side_effect=slow)
        self.build()
        self.assertEqual(len(loaded), 12)
        self.assertLessEqual(max(ahead), 3)  # with the one being read

    def test_a_new_medium_size_replaces_the_text_of_the_old_one(self):
        """An edit can leave the thumbnail's checksum as it was."""
        self.add_text("p", "blurry", edited_checksum="ed-1")
        self.library.cache_image("ed-1", "display", b"0 0 0 1\nbefore")
        self.build()
        self.library.sql("UPDATE assets SET edited_checksum = 'ed-2'")
        self.assertEqual(self.status()["text"]["waiting"], 1)
        self.library.cache_image("ed-2", "display", b"0 0 0 1\nafter")
        self.build()
        self.assertEqual((self.with_word("before"), self.with_word("after")), ([], ["p"]))
        self.ocr.read.clear()
        self.build()
        self.assertEqual(self.ocr.read, [])

    def test_a_medium_found_under_the_photos_own_key_gives_way_to_its_checksums(self):
        self.add_text("p", "blurry")
        self.library.cache_image("icloud|p", "display", b"0 0 0 1\nolder")
        self.build()
        self.library.sql("UPDATE assets SET edited_checksum = 'ed'")
        self.build()
        self.assertEqual(self.with_word("older"), ["p"])
        self.library.cache_image("ed", "display", b"0 0 0 1\nnewer")
        self.build()
        self.assertEqual((self.with_word("older"), self.with_word("newer")), ([], ["p"]))

    def test_the_better_of_two_files_of_a_kind_is_read_once(self):
        """Both keys of a rendition can be cached: the one of its checksum is the newer."""
        def clear():
            self.library.sql("DELETE FROM assets")
            self.library.sql("DELETE FROM masters")

        for tier, rendition in (("display", "medium"), ("original", "original")):
            with self.subTest(tier):
                clear()
                name = f"p-{tier}"
                self.add_text(name, "blurry")
                self.library.cache_image(f"icloud|{name}", tier, b"0 0 0 1\nolder")
                self.build()
                self.assertEqual(self.text(name)[0]["text"], "older")
                column = "assets SET edited_checksum" if tier == "display" else "masters SET original_checksum"
                self.library.sql(f"UPDATE {column} = 'ck-{tier}'")
                self.library.cache_image(f"ck-{tier}", tier, b"0 0 0 1\nnewer")
                self.build()
                self.assertEqual([(t["text"], t["rendition"]) for t in self.text(name)], [("newer", rendition)])
                self.ocr.read.clear()
                self.build()
                self.assertEqual((self.ocr.read, self.text(name)[0]["text"]), ([], "newer"))
                # Nor once the newer one has left the cache.
                (self.library.cache / f"{tier}s/{chitra_index.key_hash(f'ck-{tier}')}.jpg").unlink()
                self.build()
                self.assertEqual((self.ocr.read, self.text(name)[0]["text"]), ([], "newer"))

    def test_a_damaged_original_does_not_rule_out_a_medium_size(self):
        self.add_original("p", "damaged")
        self.assertEqual(self.build()["text"]["thumbnail_only"], 1)
        self.assertEqual(self.status()["text"]["thumbnail_only"], 1)
        self.assertEqual(self.larger("medium"), ["p"])
        self.library.cache_image("icloud|p", "display", b"0 0 0 1\ndamaged")
        self.assertEqual(self.build("--photo", "p")["text"]["thumbnail_only"], 0)  # now it is ruled out
        self.assertEqual(self.larger("medium"), [])

    def test_a_damaged_medium_size_falls_back_to_the_thumbnail(self):
        self.add_text("new", "from the thumbnail")
        self.library.cache_image("icloud|new", "display", b"0 0 0 1\ndamaged")
        self.add_text("upgraded", "read before")
        self.build()
        self.assertEqual([(t["text"], t["rendition"]) for t in self.text("new", "upgraded")],
                         [("from the thumbnail", "thumb"), ("read before", "thumb")])
        before = self.text("upgraded")
        self.library.cache_image("icloud|upgraded", "display", b"0 0 0 1\ndamaged")
        self.build()
        self.assertEqual(self.text("upgraded"), before)
        self.assertEqual(self.with_word("before"), ["upgraded"])
        # Not tried again, until it is downloaded again.
        code, lines = self.run_worker("build", "--json-progress")
        self.assertEqual((code, [line["event"] for line in lines]), (0, ["done"]))
        medium = self.library.cache / f"displays/{chitra_index.key_hash('icloud|upgraded')}.jpg"
        medium.write_bytes(b"0 0 0 1\nsharp now")
        self.build()
        self.assertEqual(self.text("upgraded")[0]["text"], "sharp now")

    def leave_the_cache_when(self, target, name: str, asset: str) -> None:
        """The app evicts the photo's medium size just before `target.name` looks at it."""
        real, path = getattr(target, name), self.library.cache / f"displays/{chitra_index.key_hash(f'icloud|{asset}')}.jpg"
        self.patch(target, name, autospec=True, side_effect=lambda *args: path.unlink(missing_ok=True) or real(*args))

    def test_a_medium_size_that_leaves_the_cache_before_it_is_compared_is_a_miss(self):
        self.add_text("p", "from the thumbnail")
        self.library.cache_image("icloud|p", "display", b"0 0 0 1\nsharp")
        self.leave_the_cache_when(chitra_index.ImageFile, "fingerprint", "p")
        self.build()
        self.assertEqual((self.text("p")[0]["text"], self.text("p")[0]["rendition"]), ("from the thumbnail", "thumb"))

    def test_a_medium_size_that_leaves_the_cache_before_it_is_read_is_a_miss(self):
        self.add_text("p", "from the thumbnail")
        self.library.cache_image("icloud|p", "display", b"0 0 0 1\nsharp")
        self.leave_the_cache_when(FakeReader, "load", "p")
        self.build()
        self.assertEqual((self.text("p")[0]["text"], self.text("p")[0]["rendition"]), ("from the thumbnail", "thumb"))

    def test_images_that_leave_the_cache_during_a_build_leave_their_photos_for_the_next(self):
        self.add_text("a", "words")
        self.add_text("b", "words")
        gone = self.library.cache / f"thumbs/{chitra_index.key_hash('ck-a')}.jpg"
        kept = gone.read_bytes()
        for target, left in ((FakeImages, "images"), (FakeReader, "text")):
            with self.subTest(left):
                gone.write_bytes(kept)
                real = target.load
                with mock.patch.object(target, "load", autospec=True,
                                       side_effect=lambda *args: gone.unlink(missing_ok=True) or real(*args)):
                    self.build()
                self.assertEqual(self.with_word("words"), ["b"])
        self.assertEqual(self.text("a")[0]["state"], "waiting")
        gone.write_bytes(kept)
        self.build()
        self.assertEqual(sorted(self.with_word("words")), ["a", "b"])

    def add_original(self, asset: str, text: str, suffix=".jpg", **columns) -> None:
        """A photo with a cached thumbnail and original."""
        self.add_text(asset, "blurry", **columns)
        self.library.sql("UPDATE masters SET original_checksum = ? WHERE master_id = ?", f"or-{asset}", f"m-{asset}")
        self.library.cache_image(f"or-{asset}", "original", b"0 0 0 1\n" + text.encode(), suffix)

    def test_the_original_of_an_unedited_photo_is_read_when_there_is_no_medium(self):
        self.add_original("p", "sharp")
        self.add_original("edited", "before the edit", has_adjustments=1)
        self.add_original("clip", "not a picture")
        self.library.sql("UPDATE masters SET item_type = 'video' WHERE master_id = 'm-clip'")
        self.add_original("heic", "damaged", ".HEIC")
        self.add_original("dng", "tiny preview", ".dng")
        self.add_original("damaged", "damaged")
        self.build()
        self.assertEqual([(t["text"], t["rendition"]) for t in self.text("p", "edited", "clip", "heic", "dng", "damaged")],
                         [("sharp", "original")] + [("blurry", "thumb")] * 5)
        # Neither tried again, nor replaced by a medium, which is no better.
        self.library.cache_image("icloud|p", "display", b"0 0 0 1\nmedium")
        code, lines = self.run_worker("build", "--json-progress")
        self.assertEqual((code, [line["event"] for line in lines]), (0, ["done"]))
        # Edited since: the original isn't the photo any more.
        self.library.sql("UPDATE assets SET has_adjustments = 1 WHERE asset_id = 'p'")
        self.assertEqual(self.status()["text"]["waiting"], 1)
        self.build()
        self.assertEqual([(t["text"], t["rendition"]) for t in self.text("p")], [("medium", "medium")])

    def test_a_damaged_medium_and_a_damaged_original_are_each_tried_once(self):
        self.add_original("p", "damaged")
        self.library.cache_image("icloud|p", "display", b"0 0 0 1\ndamaged")
        self.build()
        self.assertEqual(self.text("p")[0]["rendition"], "thumb")
        code, lines = self.run_worker("build", "--json-progress")
        self.assertEqual((code, [line["event"] for line in lines]), (0, ["done"]))

    def test_photos_that_a_larger_image_could_improve_are_listed_newest_first(self):
        for day, name in enumerate(("old", "new", "damaged", "hidden", "sharp")):
            self.add_text(name, "words", capture_epoch_ms=day)
        self.library.cache_image("icloud|damaged", "display", b"0 0 0 1\ndamaged")
        self.library.cache_image("icloud|sharp", "display", b"0 0 0 1\nwords")
        self.assertEqual(self.build()["text"]["thumbnail_only"], 3)
        self.library.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'hidden'")
        self.add_text("newest", "words", capture_epoch_ms=9)
        self.build()
        self.assertEqual(self.larger("medium"), ["newest", "new", "old"])
        self.assertEqual(self.status()["text"]["thumbnail_only"], 3)

    def test_a_larger_image_that_is_here_by_now_is_work_for_a_build(self):
        for name in ("opened", "damaged", "not"):
            self.add_text(name, "blurry")
        self.build()
        self.assertEqual(self.status()["text"]["larger_here"], 0)
        self.library.cache_image("icloud|opened", "display", b"0 0 0 1\nsharp")
        self.library.cache_image("icloud|damaged", "display", b"0 0 0 1\ndamaged")
        self.assertEqual(self.status()["text"]["larger_here"], 2)
        self.build()
        self.assertEqual((self.with_word("sharp"), self.status()["text"]["larger_here"]), (["opened"], 0))

    def test_photos_with_text_and_only_a_preview_come_first_and_are_counted(self):
        self.add_text("thumb", "blurry", capture_epoch_ms=9)
        for day, name in enumerate(("old", "new")):
            self.library.add(name, b"0 0 0 1\ntiny", tier="preview", capture_epoch_ms=day)
        self.library.add("no text", b"1 0 0 0\ntiny", tier="preview", capture_epoch_ms=5)
        self.library.add("nothing", None, media_kinds=1 << 7)  # a screenshot without any image: no download helps
        self.assertEqual(self.status()["text"], {"read": 0, "skipped": 0, "failed": 0, "waiting": 4, "needs_larger": 0,
                                                 "no_image": 1, "others": 0, "thumbnail_only": 0, "larger_here": 0})  # not yet known to hold text
        done = self.build()["text"]
        expected = {"skipped": 1, "waiting": 2, "needs_larger": 2, "no_image": 1, "thumbnail_only": 1}
        self.assertEqual({key: done[key] for key in expected}, expected)
        self.assertEqual({key: self.status()["text"][key] for key in expected}, expected)
        self.assertEqual(self.larger("medium"), ["new", "old", "thumb"])
        self.library.cache_image("icloud|old", "display", b"0 0 0 1\nsharp")
        done = self.build("--photo", "old")["text"]
        self.assertEqual((done["read"], done["waiting"], done["needs_larger"]), (1, 0, 0))  # of those named
        self.assertEqual((self.with_word("sharp"), self.larger("medium")), (["old"], ["new", "thumb"]))

    def test_status_and_a_build_count_the_same_photos_without_an_image(self):
        self.library.add("nothing", None)  # no build can tell whether it holds text
        self.library.add("screenshot", None, media_kinds=1 << 7)
        self.assertEqual(self.status()["text"]["no_image"], 1)  # before a build too
        self.assertEqual(self.build()["text"]["no_image"], 1)
        status = self.status()
        self.assertEqual((status["text"]["no_image"], status["no_image"]), (1, 2))

    def test_a_build_of_some_photos_reads_what_was_fetched_and_indexes_what_is_new(self):
        self.add_text("fetched", "blurry")
        self.add_text("not", "blurry")
        self.build()
        self.library.cache_image("icloud|fetched", "display", b"0 0 0 1\nsharp")
        self.add_text("later", "words")
        self.library.cache_image("icloud|later", "display", b"0 0 0 1\nwords")
        self.model.embedded.clear()
        done = self.build("--photo", "fetched", "--photo", "later")
        self.assertEqual((done["indexed"], done["text"]["read"], done["text"]["thumbnail_only"]), (1, 2, 0))
        self.assertEqual((self.with_word("sharp"), self.with_word("words"), self.library.indexed() >= {"later"}),
                         (["fetched"], ["later"], True))
        self.library.cache_image("icloud|not", "display", b"0 0 0 1\nsharper")
        self.assertEqual(self.build("--photo", "fetched")["text"]["read"], 0)  # only what is named

    def test_a_photo_found_to_be_a_screenshot_later_is_read(self):
        self.library.add("p", b"1 0 0 0\nBoarding pass")
        self.build()
        self.assertEqual(self.index("SELECT state FROM ocr"), [("skipped",)])
        self.library.sql("UPDATE assets SET media_kinds = 128")
        self.assertEqual(self.status()["text"]["waiting"], 1)
        self.build()
        self.assertEqual((self.with_word("boarding"), self.status()["text"]["read"]), (["p"], 1))

    # The photos not chosen for their text (#993): all are read, last, and never want a larger image.

    def add_other(self, asset: str, text: str, **columns) -> None:
        """A photo that doesn't look like it holds text."""
        self.library.add(asset, b"1 0 0 0\n" + text.encode(), **columns)

    def assertNoTextWithoutARow(self):
        self.assertEqual(self.index("SELECT rowid FROM ocr_text WHERE rowid NOT IN (SELECT id FROM ocr)"), [])

    def test_a_photo_not_chosen_waits_for_its_thumbnail_and_never_for_a_larger_image(self):
        self.add_other("shirt", "tiny", tier="preview")
        idle = {"read": 0, "skipped": 1, "failed": 0, "waiting": 0, "needs_larger": 0, "no_image": 0, "others": 0,
                "thumbnail_only": 0}
        done = self.build()
        self.assertEqual({key: done["text"][key] for key in idle}, idle)
        self.assertEqual(self.status()["text"], {**idle, "larger_here": 0})  # so the app starts nothing for it
        self.assertEqual((self.ocr.read, self.larger("medium")), ([], []))
        self.assertEqual(self.larger("thumb"), ["shirt"])  # as ever, for its faces
        self.library.cache_image("ck-shirt", "thumb", b"1 0 0 0\nMarathon 2019")
        waiting = self.status()["text"]
        self.assertEqual((waiting["waiting"], waiting["others"], waiting["needs_larger"]), (1, 1, 0))
        self.assertEqual(self.build()["text"]["read"], 1)
        self.assertEqual((self.with_word("marathon"), self.larger("medium")), (["shirt"], []))
        self.assertEqual(self.status()["text"], {**idle, "read": 1, "skipped": 0, "larger_here": 0})

    def test_a_photo_not_chosen_is_read_once_from_the_best_image_here(self):
        self.add_other("opened", "blurry")
        self.library.cache_image("icloud|opened", "display", b"1 0 0 0\nsharp")
        self.add_other("later", "blurry")
        self.build()
        self.assertEqual([(t["text"], t["rendition"]) for t in self.text("opened", "later")], [("sharp", "medium"), ("blurry", "thumb")])
        self.library.cache_image("icloud|later", "display", b"1 0 0 0\nsharp")
        status = self.status()["text"]
        self.assertEqual((status["waiting"], status["thumbnail_only"], status["larger_here"]), (0, 0, 0))
        self.ocr.read.clear()
        self.assertEqual((self.build()["text"]["read"], self.ocr.read), (0, []))

    def test_photos_not_chosen_are_read_after_all_else(self):
        self.add_text("receipt", "Total", capture_epoch_ms=1)
        self.add_other("shirt", "Marathon", capture_epoch_ms=2)
        done = []
        for target, name, note in ((FakeReader, "read", lambda reader, image: image), (FakeFaceReader, "read", lambda *_: "faces"),
                                   (chitra_index, "score_covers", lambda *_: "covers"), (chitra_index, "name_all_faces", lambda *_: "names")):
            real = getattr(target, name)
            self.patch(target, name, autospec=True, side_effect=lambda *args, real=real, note=note: done.append(note(*args)) or real(*args))
        code, lines = self.run_worker("build", "--json-progress")
        self.assertEqual((code, done), (0, ["Total", "faces", "faces", "covers", "names", "Marathon"]))
        self.assertEqual([(e["stage"], e["total"], e["again"]) for e in lines if e["event"] == "start"],
                         [("images", 2, 0), ("text", 1, 0), ("faces", 2, 0), ("text", 1, 0)])
        self.assertEqual([(e["done"], e["total"]) for e in lines if e["event"] == "progress" and e["stage"] == "text"], [(1, 1), (1, 1)])
        self.assertEqual((lines[-1]["text"]["read"], lines[-1]["text"]["provider"]), (2, "fake"))

    def test_reading_photos_not_chosen_stops_and_resumes(self):
        for i in range(5):
            self.add_other(f"p{i}", f"word{i}", capture_epoch_ms=i)
        for read, signum in enumerate((signal.SIGKILL, signal.SIGTERM), start=1):
            run = subprocess.run([sys.executable, Path(__file__).with_name("index_worker.py"), "build", *self.library.args],
                                 capture_output=True, env={**os.environ, "KILL_AFTER_TEXTS": f"{int(signum)}:1"}, timeout=60)
            self.assertEqual(run.returncode, 130 if signum == signal.SIGTERM else -signum)
            status = self.status()["text"]
            self.assertEqual((status["read"], status["waiting"], status["needs_larger"]), (read, 5 - read, 0))
        done = self.build("--limit", "1")["text"]
        self.assertEqual((done["read"], done["waiting"], self.with_word("word")), (1, 2, ["p2", "p3", "p4"]))
        self.build()
        self.assertEqual(self.ocr.read, ["word2", "word1", "word0"])  # none twice

    def test_a_build_of_some_photos_leaves_those_not_chosen_to_a_build_of_all(self):
        self.add_other("shirt", "tiny", tier="preview")
        self.build()
        self.library.cache_image("ck-shirt", "thumb", b"1 0 0 0\nMarathon\nface 1 0 0 0")  # downloaded for its faces
        done = self.build("--photo", "shirt")
        self.assertEqual((done["faces"]["read"], done["text"]["read"], self.ocr.read), (1, 0, []))
        self.assertEqual((done["text"]["waiting"], done["text"]["others"], done["text"]["more"]), (1, 1, False))
        self.assertEqual((self.status()["text"]["waiting"], self.status()["text"]["others"]), (1, 1))
        self.assertEqual((self.build()["text"]["read"], self.with_word("marathon")), (1, ["shirt"]))
        self.assertEqual((self.status()["text"]["waiting"], self.status()["text"]["others"]), (0, 0))

    def test_a_build_that_others_follow_leaves_those_not_chosen_to_the_last(self):
        self.add_other("shirt", "Marathon")
        self.add_text("receipt", "Total")
        done = self.build("--no-names")["text"]
        self.assertEqual((done["read"], done["waiting"], done["others"], done["more"], self.ocr.read), (1, 1, 1, False, ["Total"]))
        self.assertEqual((self.build()["text"]["read"], self.with_word("marathon"), self.status()["text"]["others"]), (1, ["shirt"], 0))

    def test_a_build_reads_photos_not_chosen_for_a_while_and_the_next_goes_on(self):
        for i in range(3):
            self.add_other(f"p{i}", f"word{i}", capture_epoch_ms=i)
            self.add_text(f"sign{i}", f"sign{i}", capture_epoch_ms=i)
        self.patch(chitra_index, "OTHERS_SECONDS", new=0)
        left = []
        for _ in range(4):
            done = self.build()["text"]
            left.append((done["read"], done["waiting"], done["others"], done["needs_larger"], done["more"]))
            self.assertEqual(self.status()["text"]["others"], done["others"])
        self.assertEqual(left, [(4, 2, 2, 0, True), (1, 1, 1, 0, True), (1, 0, 0, 0, False), (0, 0, 0, 0, False)])  # the chosen all at once
        self.assertEqual(self.ocr.read, ["sign2", "sign1", "sign0", "word2", "word1", "word0"])

    def test_a_build_that_gets_no_further_asks_for_no_other(self):
        for i in range(3):
            self.add_other(f"p{i}", f"word{i}", capture_epoch_ms=i)
        self.patch(chitra_index, "OTHERS_SECONDS", new=0)
        with mock.patch.object(FakeReader, "read", side_effect=chitra_index.ReadFailed("no memory")):
            done = self.build()["text"]
        self.assertEqual((done["read"], done["failed"], done["others"], done["more"]), (0, 1, 3, False))
        self.add_other("damaged", "damaged", capture_epoch_ms=9)  # it isn't tried again, so the next one does get further
        done = self.build()["text"]
        self.assertEqual((done["read"], done["failed"], done["others"], done["more"]), (0, 1, 3, True))

    def gpu_runtime(self, downloaded: bool, **does) -> list[str]:
        """A GPU whose software is here or not. What a build does about it, `does` taking the place of a "download" or "restart"."""
        done = []
        self.model.gpu_runtime = True
        self.patch(chitra_index, "gpu_problem", return_value=None)
        self.patch(chitra_index, "uv_path", return_value="uv")
        self.patch(chitra_index, "gpu_runtime_downloaded", return_value=downloaded)
        for target, name in ((chitra_index.subprocess, "run"), (chitra_index.os, "execve")):
            what = {"run": "download", "execve": "restart"}[name]
            self.patch(target, name, side_effect=lambda *_, what=what, **__: (
                done.append(what), does.get(what, lambda: None)(), mock.Mock(returncode=0))[-1])
        return done

    def test_a_restart_on_the_gpu_for_photos_not_chosen_comes_before_the_faces_are_named(self):
        self.add_other("shirt", "Marathon")
        self.build()
        self.index("UPDATE ocr SET model = NULL, rendition = NULL")
        done = self.gpu_runtime(downloaded=False)
        self.patch(chitra_index, "name_all_faces", side_effect=lambda *_: done.append("names"))
        self.build()
        self.assertEqual((done, self.ocr.read), (["download", "restart", "names"], ["Marathon", "Marathon"]))
        done.clear()
        self.build()  # with none left to read nothing needs the GPU
        self.assertEqual(done, ["names"])

    def test_a_restart_on_the_gpu_for_photos_not_chosen_comes_before_the_rest_of_the_build(self):
        self.add_other("shirt", "Marathon")
        self.build()
        self.index("UPDATE ocr SET model = NULL, rendition = NULL")
        done = self.gpu_runtime(downloaded=True, restart=mock.Mock(side_effect=chitra_index.Cancelled))  # it doesn't return
        with mock.patch.object(chitra_index, "embedded_rows") as rest:  # all of it is done again after the restart, in every build
            self.assertFails("cancelled", "build", "--json-progress")
        rest.assert_not_called()
        self.assertEqual(done, ["restart"])

    def test_text_of_an_edited_photo_leaves_before_the_gpu_software_is_downloaded(self):
        self.add_other("shirt", "Marathon")
        self.add_other("edited", "secret")
        self.build()
        self.index("UPDATE ocr SET model = NULL, rendition = NULL WHERE asset_id = 'shirt'")
        self.library.sql("UPDATE masters SET thumb_checksum = 'ck-2' WHERE master_id = 'm-edited'")
        self.assertEqual(self.with_word("secret"), ["edited"])
        done = self.gpu_runtime(downloaded=False, download=mock.Mock(side_effect=chitra_index.Cancelled))
        self.assertFails("cancelled", "build", "--json-progress")
        self.assertEqual((done, self.with_word("secret")), (["download"], []))

    def test_gpu_software_that_cannot_be_used_is_said_once(self):
        self.add_text("receipt", "Total")
        self.add_other("shirt", "Marathon")
        self.gpu_runtime(downloaded=False)
        for name, options, said in (("run", {"return_value": mock.Mock(returncode=1)}, "The GPU runtime couldn't be installed"),
                                    ("uv_path", {"return_value": None}, "uv not found")):
            with self.subTest(said), mock.patch.object(chitra_index.subprocess if name == "run" else chitra_index, name, **options):
                code, lines = self.run_worker("build", "--json-progress")
                warnings = [(e["code"], e["message"]) for e in lines if e["event"] == "warning"]
                self.assertEqual((code, warnings), (0, [("gpu_runtime", f"{said}, using the CPU")]))
                self.index("UPDATE ocr SET model = NULL, rendition = NULL")  # only the other is to be read again

    def test_a_gpu_that_fails_at_text_is_not_tried_again_for_the_others(self):
        self.add_text("receipt", "Total")
        self.add_other("shirt", "Marathon")
        self.patch(chitra_index, "gpu_problem", return_value=None)
        real = FakeReader.read

        def read(reader, image):
            if reader.provider == "cuda":
                raise RuntimeError("out of memory")
            return real(reader, image)
        self.patch(FakeReader, "read", autospec=True, side_effect=read)
        code, lines = self.run_worker("build", "--json-progress")
        self.assertEqual((code, sum(e.get("code") == "gpu_runtime" for e in lines), self.ocr.read), (0, 1, ["Total", "Marathon"]))

    def test_a_gpu_that_fails_at_photos_or_faces_is_not_tried_for_the_others(self):
        for fake, method in ((FakeImages, "embed"), (FakeFaceReader, "read")):
            with self.subTest(method):
                self.add_other(method, "Marathon\nface 1 0 0 0")
                real = getattr(fake, method)

                def fails(model, images, real=real):
                    if model.provider == "cuda":
                        raise RuntimeError("out of memory")
                    return real(model, images)
                with mock.patch.object(chitra_index, "gpu_problem", return_value=None), \
                        mock.patch.object(fake, method, autospec=True, side_effect=fails):
                    code, lines = self.run_worker("build", "--json-progress")
                self.assertEqual((code, sum(e.get("code") == "gpu_runtime" for e in lines)), (0, 1))
                self.assertEqual((lines[-1]["text"]["read"], lines[-1]["text"]["provider"]), (1, "fake"))

    def test_the_time_asleep_counts_for_how_long_photos_not_chosen_are_read(self):
        for i in range(3):
            self.add_other(f"p{i}", f"word{i}")
        clock = iter([1000.0])  # the computer sleeps while the first is read
        self.patch(chitra_index.time, "clock_gettime", side_effect=lambda which: next(clock, 1000.0 + chitra_index.OTHERS_SECONDS))
        done = self.build()["text"]
        self.assertEqual((done["read"], done["others"], done["more"]), (1, 2, True))

    def test_a_build_that_others_follow_counts_the_rest_without_their_files(self):
        for i in range(4):
            self.add_other(f"p{i}", f"word{i}", capture_epoch_ms=i)
        self.add_other("gone", "Marathon", capture_epoch_ms=-1)  # the last
        self.patch(chitra_index, "OTHERS_SECONDS", new=0)
        self.build()
        (self.library.cache / f"thumbs/{chitra_index.key_hash('ck-gone')}.jpg").unlink()
        said = []
        while not said or said[-1][1]:
            done = self.build()["text"]
            said.append((done["others"], done["more"]))
        self.assertEqual(said, [(3, True), (2, True), (0, False)])  # so "gone" doesn't keep it going

    def test_a_build_looks_for_the_files_of_few_photos_not_chosen(self):
        for i in range(30):
            self.add_other(f"p{i:02}", f"word{i}", capture_epoch_ms=i)
        self.patch(chitra_index, "OTHERS_SECONDS", new=0)
        self.build()
        looked = self.patch(chitra_index, "files_to_read", side_effect=chitra_index.files_to_read)
        self.patch(chitra_index, "text_known", return_value=chitra_index.Counter())  # it counts all of them, at the end
        self.assertEqual(self.build()["text"]["read"], 1)
        again = [call for call in looked.call_args_list if call.args[3]]  # the others are for the faces, which are known
        self.assertLess(len(again), 10)

    def test_the_photos_not_chosen_are_counted_by_what_the_catalog_says_is_here(self):
        self.add_other("here", "Marathon", capture_epoch_ms=1)
        self.add_other("gone", "Marathon", capture_epoch_ms=2)
        self.add_other("small", "tiny", tier="preview", capture_epoch_ms=3)
        (self.library.cache / f"thumbs/{chitra_index.key_hash('ck-gone')}.jpg").unlink()
        self.library.cache_image("ck-gone", "preview", b"1 0 0 0")
        code, lines = self.run_worker("build", "--json-progress")
        said = [(e["event"], e.get("done"), e["total"]) for e in lines if e.get("stage") == "text"]
        self.assertEqual((code, said), (0, [("start", None, 2), ("progress", 1, 2)]))  # "gone" is missed once it comes up
        self.assertEqual({key: lines[-1]["text"][key] for key in ("read", "failed", "others", "more")},
                         {"read": 1, "failed": 0, "others": 0, "more": False})
        self.assertEqual(self.build()["text"]["provider"], None)  # nothing starts for it alone

    def test_a_build_says_which_failures_the_next_one_tries_again(self):
        self.add_text("receipt", "damaged\nface 1 0 0 0")
        self.add_other("shirt", "damaged\nface 1 0 0 0")
        done = self.build()
        self.assertEqual([(done[part]["failed"], done[part]["later"]) for part in ("text", "faces")], [(2, 0), (2, 0)])
        self.add_text("bill", "Total\nface 1 0 0 0")
        self.add_other("sign", "Marathon\nface 1 0 0 0")
        with mock.patch.object(FakeReader, "read", side_effect=chitra_index.ReadFailed("no memory")), \
                mock.patch.object(FakeFaceReader, "read", side_effect=chitra_index.ReadFailed("no memory")):
            done = self.build()
        self.assertEqual([(done[part]["failed"], done[part]["later"]) for part in ("text", "faces")], [(2, 2), (2, 2)])

    def test_an_index_from_before_all_were_read_reads_only_the_others(self):
        self.add_text("receipt", "Total")
        self.add_other("shirt", "Marathon")
        self.build()
        # What the builds before left of a photo not chosen: a row with nothing but the rule.
        self.index("DELETE FROM ocr_text WHERE rowid IN (SELECT id FROM ocr WHERE state = 'skipped')")
        self.index("UPDATE ocr SET model = NULL, rendition = NULL, medium_key = NULL, width = NULL, height = NULL WHERE state = 'skipped'")
        before = self.index("SELECT * FROM ocr WHERE state = 'read'"), self.index("SELECT * FROM face_photos")
        for seen in (self.ocr.read, self.model.embedded, self.faces.looked_at):
            seen.clear()
        self.assertEqual((self.with_word("marathon"), self.status()["text"]["waiting"]), ([], 1))
        self.build()
        self.assertEqual((self.ocr.read, self.model.embedded, self.faces.looked_at), (["Marathon"], [], []))
        self.assertEqual((self.with_word("marathon"), self.with_word("total")), (["shirt"], ["receipt"]))
        self.assertEqual((self.index("SELECT * FROM ocr WHERE state = 'read'"), self.index("SELECT * FROM face_photos")), before)

    def test_a_photo_chosen_after_it_was_read_keeps_its_text_until_a_larger_image_is_read(self):
        def screenshot():
            self.library.sql("UPDATE assets SET media_kinds = 128")

        def rule():
            self.model.text_prompts = ("1 0 0 0",)

        for chosen_by in (screenshot, rule):
            with self.subTest(chosen_by.__name__):
                self.library.sql("DELETE FROM assets")
                self.library.sql("DELETE FROM masters")
                self.add_other(name := f"p-{chosen_by.__name__}", "Marathom")
                self.build()
                self.library.cache_image(f"ck-{name}", "preview", b"1 0 0 0")
                self.library.sql("DELETE FROM cache_entries WHERE tier = 'thumb'")
                chosen_by()
                self.assertEqual((self.status()["text"]["waiting"], self.status()["text"]["needs_larger"]), (1, 0))  # to be decided
                done = self.build()["text"]
                self.assertEqual((done["waiting"], done["needs_larger"], self.larger("medium")), (1, 1, [name]))
                self.assertEqual((self.text(name)[0]["state"], self.with_word("marathom")), ("waiting", [name]))
                self.library.cache_image(f"icloud|{name}", "display", b"1 0 0 0\nMarathon 2019")
                self.build("--photo", name)
                read = self.text(name)[0]
                self.assertEqual((read["state"], read["rendition"], read["text"]), ("read", "medium", "Marathon 2019"))
                self.assertEqual((self.with_word("marathom"), self.index("SELECT COUNT(*) FROM ocr_text")), ([], [(1,)]))
                self.assertNoTextWithoutARow()

    def test_text_read_from_a_larger_image_outlasts_it_when_its_photo_is_chosen(self):
        for name, key, tier, model in (("medium", "icloud|medium", "display", None), ("original", "o1", "original", None),
                                       ("thumb", None, None, None), ("older", "icloud|older", "display", "an older one")):
            with self.subTest(name):
                self.library.sql("DELETE FROM assets")
                self.library.sql("DELETE FROM masters")
                self.add_other(name, "blurry")
                if name == "original":
                    self.library.sql("UPDATE masters SET original_checksum = 'o1'")
                if key:
                    self.library.cache_image(key, tier, b"1 0 0 0\nsharp")
                self.build()
                if model:
                    self.index(f"UPDATE ocr SET model = '{model}'")
                self.library.sql("DELETE FROM cache_entries WHERE tier IN ('display', 'original')")
                self.library.sql("UPDATE assets SET media_kinds = 128")  # iCloud says only now that it is a screenshot
                self.ocr.read.clear()
                self.build()
                again = key is None or model is not None
                [read] = self.text(name)
                self.assertEqual((read["state"], read["text"], self.ocr.read), ("read", "blurry", ["blurry"]) if again else ("read", "sharp", []))
                self.assertEqual(self.larger("medium"), [name] if again else [])
                if not again:  # and as of any photo that was read, a better one that comes later is read
                    self.assertEqual(self.build()["text"]["read"], 0)
                self.assertNoTextWithoutARow()

    def test_deciding_again_on_a_photo_not_chosen_keeps_what_was_read(self):
        self.add_other("shirt", "tiny", tier="preview")
        self.library.cache_image("icloud|shirt", "display", b"1 0 0 0\nMarathon")
        self.build()
        before = self.text("shirt")
        self.ocr.read.clear()

        def decided_again():
            self.build()
            self.assertEqual((self.ocr.read, self.text("shirt"), self.with_word("marathon")), ([], before, ["shirt"]))
            self.assertEqual(self.index("SELECT rule, (SELECT COUNT(*) FROM ocr_text) FROM ocr"), [(chitra_index.text_rule(self.model), 1)])
            self.assertNoTextWithoutARow()

        self.library.cache_image("ck-shirt", "thumb", b"1 1 0 0\nblurry")
        decided_again()
        self.assertEqual(self.embedded_from()["shirt"][0], "thumb")  # by another vector
        self.model.text_prompts = ("0 0 1 0",)
        decided_again()  # by another rule

    def test_a_sharper_picture_can_choose_a_photo_that_was_read(self):
        self.add_other("sign", "tiny", tier="preview")
        self.library.cache_image("icloud|sign", "display", b"1 0 0 0\nHarbour")
        self.build()
        self.library.cache_image("ck-sign", "thumb", b"0 0 0 1\nblurry")
        self.build()
        self.assertEqual([(t["state"], t["text"]) for t in self.text("sign")], [("read", "Harbour")])
        self.assertEqual(self.index("SELECT state FROM ocr"), [("read",)])
        self.assertEqual(self.index("SELECT COUNT(*) FROM ocr_text"), [(1,)])
        self.assertNoTextWithoutARow()

    def test_an_edited_or_deleted_photo_that_was_not_chosen_loses_its_text(self):
        for name in ("edited", "cropped", "deleted", "kept"):
            self.add_other(name, "secret")
        self.library.sql("UPDATE assets SET edited_checksum = 'ed-1' WHERE asset_id = 'cropped'")
        self.library.cache_image("ed-1", "display", b"1 0 0 0\nsecret")  # only its medium size will say it was edited
        self.build()
        self.assertEqual(len(self.with_word("secret")), 4)
        self.library.sql("UPDATE masters SET thumb_checksum = 'ck-2' WHERE master_id = 'm-edited'")
        self.library.cache_image("ck-2", "preview", b"1 0 0 0")
        self.library.sql("UPDATE assets SET edited_checksum = 'ed-2' WHERE asset_id = 'cropped'")
        (self.library.cache / f"thumbs/{chitra_index.key_hash('ck-cropped')}.jpg").unlink()
        self.library.cache_image("ck-cropped", "preview", b"1 0 0 0")
        self.library.sql("DELETE FROM assets WHERE asset_id = 'deleted'")
        status = self.status()["text"]
        self.assertEqual((status["waiting"], status["needs_larger"]), (2, 0))  # to be decided on, which needs no larger image
        self.build()
        self.assertEqual((self.with_word("secret"), self.index("SELECT COUNT(*) FROM ocr_text")), (["kept"], [(1,)]))
        self.assertNoTextWithoutARow()
        self.assertEqual(self.status()["text"]["needs_larger"], 0)

    def test_a_damaged_image_of_a_photo_not_chosen_is_tried_once(self):
        self.add_other("damaged", "damaged")
        self.add_other("opened", "tiny", tier="preview")
        self.library.cache_image("icloud|opened", "display", b"1 0 0 0\ndamaged")
        self.assertEqual(self.build()["text"]["failed"], 2)
        status = self.status()["text"]
        self.assertEqual((status["failed"], status["skipped"], status["waiting"]), (1, 1, 0))
        self.assertEqual(self.build()["text"]["provider"], None)
        self.library.cache_image("ck-opened", "thumb", b"1 0 0 0\nMarathon")  # the other still has its thumbnail to come
        self.build()
        self.assertEqual(self.with_word("marathon"), ["opened"])

    def test_a_photo_not_chosen_that_fails_while_it_is_read_is_tried_again(self):
        self.add_other("shirt", "Marathon")
        with mock.patch.object(FakeReader, "read", side_effect=chitra_index.ReadFailed("no memory")):
            self.build()
        self.assertEqual(self.status()["text"]["waiting"], 1)
        self.build()
        self.assertEqual(self.with_word("marathon"), ["shirt"])

    def test_the_text_of_an_edited_photo_leaves_at_once(self):
        """Even when its new image isn't cached yet, or the build stops before it gets there."""
        for name in ("uncached", "cached"):
            self.add_text(name, "secret")
        self.build()
        for name in ("uncached", "cached"):
            self.library.sql(f"UPDATE masters SET thumb_checksum = 'new-{name}' WHERE master_id = 'm-{name}'")
        self.library.cache_image("new-cached", "thumb", b"0 0 0 1\nredacted")
        self.patch(FakeImages, "embed", side_effect=chitra_index.Cancelled)
        self.assertFails("cancelled", "build", "--json-progress")
        self.assertEqual(self.with_word("secret"), [])
        for read in self.text("uncached", "cached"):
            self.assertEqual((read["text"], read["rendition"], read["width"]), (None, None, None))

    def test_reading_stops_and_resumes(self):
        for i in range(4):
            self.add_text(f"p{i}", f"word{i}")
        for read, signum in enumerate((signal.SIGKILL, signal.SIGTERM), start=1):
            run = subprocess.run([sys.executable, Path(__file__).with_name("index_worker.py"), "build", *self.library.args],
                                 capture_output=True, env={**os.environ, "KILL_AFTER_TEXTS": f"{int(signum)}:1"}, timeout=60)
            self.assertEqual(run.returncode, 130 if signum == signal.SIGTERM else -signum)
            self.assertEqual((self.status()["text"]["read"], self.status()["pending"]), (read, 0))
        self.build("--limit", "1")
        self.assertEqual(self.status()["text"]["waiting"], 1)
        self.build()
        self.assertEqual(len(self.with_word("word")), 4)

    def test_reading_hands_over_to_the_cpu_when_the_gpu_fails(self):
        for i in range(3):
            self.add_text(f"p{i}", f"word{i}")
        chitra_index.gpu_problem.return_value = None
        read = FakeReader.read

        def fail(reader, image):
            if reader.provider == "cuda" and reader.ocr.read:
                raise RuntimeError("out of memory")
            return read(reader, image)

        self.patch(FakeReader, "read", autospec=True, side_effect=fail)
        code, lines = self.run_worker("build", "--json-progress")
        self.assertEqual((code, [e["code"] for e in lines if e["event"] == "warning"]), (0, ["gpu_runtime"]))
        self.assertEqual((lines[-1]["text"]["provider"], lines[-1]["text"]["read"]), ("fake", 3))

    def test_text_from_a_photo_cannot_control_a_terminal(self):
        self.add_text("p", "word \x1b[2J\u202e end")
        self.build()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            chitra_index.main(["text", "p", *self.library.args], self.model, self.ocr, self.faces)
        self.assertEqual(out.getvalue(), "icloud  p  read  thumb  14  1  word  [2J  end\n")

    def test_the_catalog_is_never_written(self):
        self.library.add("p", b"1 0 0 0")
        before = self.library.catalog.read_bytes()
        self.build()
        self.status()
        self.assertEqual(self.library.catalog.read_bytes(), before)

    def test_embed_gives_the_vector_the_app_compares_with(self):
        self.assertFails("model_missing", "embed", "--text", "3 4 0 0", "--json")
        self.library.add("p", b"3 4 0 0")
        self.build()
        code, [answer] = self.run_worker("embed", "--text", "3 4 0 0", "--json")
        self.assertEqual((code, answer), (0, {"model": "fake", "revision": "1", "vector": b64encode(vector("3 4 0 0")).decode()}))
        self.assertFails("usage", "embed", "--json")
        (self.library.data / "index.db").unlink()  # it takes the model alone
        self.assertEqual(self.run_worker("embed", "--text", "3 4 0 0", "--json")[1], [answer])

    def test_a_helper_describes_one_after_another(self):
        command = [sys.executable, str(ROOT / "tests/index_worker.py"), "embed", "--serve", "--json", *self.library.args]

        def serve(lines: str, **env: str) -> tuple[int, list[dict]]:
            run = subprocess.run(command, input=lines, stdout=subprocess.PIPE, text=True, timeout=60, env=os.environ | env)
            return run.returncode, [json.loads(line) for line in run.stdout.splitlines()]

        code, [failure] = serve('{"text": "3 4 0 0"}\n')
        self.assertEqual((code, failure["error"]["code"]), (chitra_index.EXIT["model_missing"], "model_missing"))
        self.library.add("p", b"3 4 0 0")
        self.build()
        texts = ("3 4 0 0", "0 1 0 0", "3 4 0 0")
        one_by_one = [self.run_worker("embed", "--text", text, "--json")[1][0] for text in texts]
        # Until the input ends, or a line that makes no sense.
        lines = "".join(json.dumps({"text": text}) + "\n" for text in texts)
        self.assertEqual(serve(lines), (0, one_by_one))
        code, answers = serve(lines + "nonsense\n" + lines)
        self.assertEqual((code, answers[:-1], answers[-1]["error"]["code"]), (chitra_index.EXIT["internal"], one_by_one, "internal"))
        # Or until nothing comes for a while, here with the input still open.
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                              env=os.environ | {"SERVE_IDLE": "0.2"}) as helper:
            helper.stdin.write(lines)
            helper.stdin.flush()
            self.assertEqual([json.loads(line) for line in helper.stdout], one_by_one)
            self.assertEqual(helper.wait(60), 0)
        # A SIGTERM doesn't wait for Python, which can't run while the model's code hangs. Nor does the end of who reads.
        for end, code in ((lambda helper: helper.terminate(), -signal.SIGTERM), (lambda helper: helper.stdout.close(), 0)):
            with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as helper:
                helper.stdin.write(lines.splitlines(keepends=True)[0])  # no more, or it may be printing when nobody reads
                helper.stdin.flush()
                self.assertEqual(json.loads(helper.stdout.readline()), one_by_one[0])
                end(helper)
                self.assertEqual(helper.wait(60), code)
        self.assertFails("usage", "embed", "--serve", "--text", "x", "--json")

    def test_onnxruntime_reports_nothing(self):
        """What is indexed and searched for stays here. (tests/test_index_model.py: with the real one.)"""
        source = WORKER.read_text()
        self.assertEqual(os.environ["ORT_DISABLE_TELEMETRY"], "1")
        self.assertLess(source.index('os.environ["ORT_DISABLE_TELEMETRY"]'), source.index("import onnxruntime"))

    def test_the_app_expects_this_index(self):
        reader = (WORKER.parents[2] / "src/indexreader.cpp").read_text()
        model = chitra_index.Siglip2
        self.assertIn(f'kFormatVersion = "{chitra_index.FORMAT_VERSION}";', reader)
        self.assertIn(f'kModel = "{model.name} {model.revision} {model.dim}";', reader)
        self.assertIn(f'kFaceModel = "{chitra_index.Faces.name} 128 ', reader)
        # The words of a description are split and folded as the text of photos is.
        self.build()
        [[table]] = self.index("SELECT sql FROM sqlite_schema WHERE name = 'ocr_text'")
        self.assertIn("tokenize = 'unicode61 remove_diacritics 2'", table)
        self.assertIn('options[] = {"remove_diacritics", "2"};', reader)
        self.assertIn('"unicode61"', reader)

    def test_gpu_runtime_pins_match_the_scripts_own(self):
        block = re.search(r"^# /// script\n(.*?)^# ///$", WORKER.read_text(), re.M | re.S).group(1)
        script = tomllib.loads(re.sub(r"^# ?", "", block, flags=re.M))
        gpu = [dep.replace("-gpu[cuda,cudnn]", "") for dep in chitra_index.GPU_DEPENDENCIES]
        self.assertEqual(gpu, script["dependencies"])
        self.assertEqual(chitra_index.EXCLUDE_NEWER, script["tool"]["uv"]["exclude-newer"])

    def test_a_build_is_told_to_be_gentle(self):
        self.library.add("p", b"1 0 0 0")
        seen = []
        embedder = self.model.image_embedder
        self.model.image_embedder = lambda *args: seen.append(chitra_index.gentle) or embedder(*args)
        self.build("--gentle")
        self.library.add("q", b"1 0 0 0")
        self.build()
        self.assertEqual(seen, [True, False])


class ThreadsTest(unittest.TestCase):
    """What the real models are set up with (#840), with stand-ins for their runtimes."""

    def options(self, cores: int, use_gpu: bool = False, gentle: bool = False) -> dict[str, types.SimpleNamespace]:
        made = {}

        class Options:
            def __init__(self):
                self.intra_op_num_threads, self.entries = 0, {}

            def add_session_config_entry(self, key, value):
                self.entries[key] = value

            def add_initializer(self, name, value):
                pass

        def session(path, options, providers):
            made[path] = options
            return mock.Mock(get_providers=lambda: [providers[0][0]])

        class OrtInferSession:
            @staticmethod
            def _init_sess_opts(config):
                return Options()

        class RapidOcr:  # it makes each model's session when that is first asked for, from its engine's settings
            def __init__(self, params):
                self.cuda = params.get("EngineConfig.onnxruntime.use_cuda", False)
                for part in ("det", "cls", "rec"):
                    setattr(self, f"_load_{part}_model", partial(self.load, f"text {part}"))

            def load(self, name):
                made.setdefault(name, OrtInferSession._init_sess_opts({"use_cuda": self.cuda}))
                provider = "CUDAExecutionProvider" if self.cuda else "CPUExecutionProvider"
                return mock.Mock(session=mock.Mock(session=mock.Mock(get_providers=lambda: [provider])))

            def __call__(self, image):
                pass

        own = OrtInferSession._init_sess_opts
        runtime = mock.Mock(SessionOptions=Options, InferenceSession=session)
        ocr = mock.MagicMock(__file__="", RapidOCR=RapidOcr)
        numpy = mock.MagicMock()
        numpy.mgrid.__getitem__.return_value = mock.MagicMock(), mock.MagicMock()
        modules = {"numpy": numpy, "onnxruntime": runtime, "sentencepiece": mock.Mock(), "rapidocr": ocr,
                   "rapidocr.inference_engine": ocr, "rapidocr.inference_engine.onnxruntime": ocr,
                   "rapidocr.inference_engine.onnxruntime.main": mock.Mock(OrtInferSession=OrtInferSession)}
        with mock.patch.dict(sys.modules, modules), mock.patch.object(os, "cpu_count", return_value=cores), \
                mock.patch.object(chitra_index, "gentle", gentle):
            chitra_index.SiglipImages("images", 384, use_gpu)
            chitra_index.FaceReader("detector", "embedder", use_gpu)
            chitra_index.SiglipTexts(mock.Mock(token_table=("table", 0, (1, 1)), path=lambda *_: "prompts"), Path())
            reader = chitra_index.TextReader({}, use_gpu)
            self.assertEqual(reader.provider, "cuda" if use_gpu else "cpu")
            self.assertIs(OrtInferSession._init_sess_opts, own)
            for load in (reader.engine._load_det_model, reader.engine._load_cls_model, reader.engine._load_rec_model):
                load()  # as reading the first photo does
        return made

    def test_text_and_faces_take_few_threads_that_sleep_while_they_wait(self):
        for cores, threads in ((24, 4), (8, 4), (4, 0)):  # 0: the runtime's own count
            made = self.options(cores)
            for name in ("detector", "embedder", "text det", "text cls", "text rec"):
                with self.subTest(cores=cores, model=name):
                    self.assertEqual(made[name].intra_op_num_threads, threads)
                    self.assertEqual(made[name].entries, {"session.intra_op.allow_spinning": "0"})

    def test_on_battery_every_model_takes_few_threads(self):
        made, few = self.options(24, gentle=True), chitra_index.BATTERY_THREADS
        self.assertEqual({name: options.intra_op_num_threads for name, options in made.items()},
                         dict.fromkeys(("images", "detector", "embedder", "prompts", "text det", "text cls", "text rec"), few))
        self.assertEqual({options.entries.get("session.intra_op.allow_spinning") for options in made.values()}, {"0"})
        self.assertEqual({name: options.intra_op_num_threads for name, options in self.options(24, use_gpu=True, gentle=True).items()},
                         {"images": 0, "detector": 0, "embedder": 0, "prompts": few,  # these are always on the CPU
                          "text det": 0, "text cls": 0, "text rec": 0})

    def test_on_battery_a_gpu_still_gets_its_photos_as_fast(self):
        for gentle, provider, workers in ((True, "cpu", 1), (True, "cuda", 8), (False, "cpu", 8)):
            with self.subTest(gentle=gentle, provider=provider), mock.patch.object(chitra_index, "gentle", gentle), \
                    mock.patch.object(os, "cpu_count", return_value=24), \
                    mock.patch.object(chitra_index, "ThreadPoolExecutor", wraps=chitra_index.ThreadPoolExecutor) as pool:
                self.assertEqual(list(chitra_index.decoded(str.upper, [("a", "b")], 2, provider)), [(("a", "b"), "B")])
                pool.assert_called_once_with(workers)

    def test_describing_photos_and_the_gpu_keep_the_runtimes_thread_count(self):
        for made in ({"images": self.options(24)["images"]}, self.options(24, use_gpu=True)):
            for name, options in made.items():
                with self.subTest(model=name):
                    self.assertEqual(options.intra_op_num_threads, 0)

    def test_no_model_spins_while_it_waits(self):
        for cores, use_gpu, gentle in ((24, False, False), (24, True, False), (24, False, True), (24, True, True), (4, False, False)):
            made = self.options(cores, use_gpu, gentle)
            self.assertEqual(set(made), {"images", "detector", "embedder", "prompts", "text det", "text cls", "text rec"})
            for name, options in made.items():
                with self.subTest(cores=cores, use_gpu=use_gpu, gentle=gentle, model=name):
                    self.assertEqual(options.entries, {"session.intra_op.allow_spinning": "0"})


if __name__ == "__main__":
    unittest.main()
