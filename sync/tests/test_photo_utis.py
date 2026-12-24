"""Photo formats pyicloud has no UTI entry for (WebP, AVIF, ...) sync, and download, as photos (#275).

These tests build real pyicloud ``PhotoAsset`` objects from CloudKit-shaped records, so they
cover pyicloud's own choice of item type and resource set, not a stub of it.
"""

from __future__ import annotations

import base64
import unittest
from types import SimpleNamespace

from pyicloud.services.photos.service import PhotoAsset

from chitra_sync import records as records_mod


def _token(name: str) -> dict:
    return {"downloadURL": f"https://cvws.icloud-content.com/{name}", "size": 1000}


def _fingerprint(name: str) -> dict:
    return _field(f"fp-{name}")


def _field(value: object) -> dict:
    return {"value": value}


def _asset(filename: str, uti: str, *, video: bool = False) -> PhotoAsset:
    master_fields = {
        "filenameEnc": _field(base64.b64encode(filename.encode()).decode()),
        "itemType": _field(uti),
        "resOriginalRes": _field(_token("original")),
        "resOriginalFileType": _field(uti),
        "resOriginalWidth": _field(640),
        "resOriginalHeight": _field(480),
        "resJPEGThumbRes": _field(_token("jpeg-thumb")),
        "resJPEGThumbFileType": _field("public.jpeg"),
        "resJPEGThumbFingerprint": _fingerprint("thumb"),
        "resJPEGMedRes": _field(_token("jpeg-med")),
        "resJPEGMedFileType": _field("public.jpeg"),
        "resJPEGMedFingerprint": _fingerprint("med"),
        "resOriginalFingerprint": _fingerprint("original"),
    }
    if video:
        master_fields["resVidSmallRes"] = _field(_token("vid-small"))
        master_fields["resVidMedRes"] = _field(_token("vid-med"))
    master = {"recordName": "M1", "recordType": "CPLMaster", "fields": master_fields}
    asset = {
        "recordName": "A1",
        "recordType": "CPLAsset",
        "fields": {"assetDate": _field(1700000000000), "masterRef": _field({"recordName": "M1"})},
    }
    return PhotoAsset(SimpleNamespace(), master, asset)


def _url_for_tier(asset: PhotoAsset, row: records_mod.AssetRow, tier: str) -> str | None:
    """The URL the download path would fetch for ``tier``: the first candidate version the asset offers."""
    info = {"filename": row.filename, "item_type": row.item_type}
    _, _, candidates = records_mod._cache_plan_for_info(row.asset_id, tier, info)
    return next((asset.download_url(v) for v in candidates if v in asset.versions), None)


class PhotoUtiTests(unittest.TestCase):
    PHOTOS = (
        ("org.webmproject.webp", "Photo.WEBP", ".WEBP"),
        ("public.avif", "Photo.AVIF", ".AVIF"),
        ("public.jpeg-xl", "Photo.JXL", ".JXL"),
        ("com.compuserve.gif", "Photo.GIF", ".GIF"),
        ("public.tiff", "Photo.TIF", ".TIFF"),
    )

    def test_photo_formats_are_images_that_download_their_jpegs_and_original(self) -> None:
        for uti, filename, ext in self.PHOTOS:
            with self.subTest(uti=uti):
                asset = _asset(filename, uti)
                row = records_mod._asset_to_row(asset, "PrimarySync")
                self.assertEqual(row.item_type, "image")
                self.assertFalse(row.media_kinds & records_mod.MEDIA_VIDEO)
                self.assertEqual(row.duration_ms, 0)
                self.assertEqual(
                    (row.thumb_checksum, row.medium_checksum, row.edited_checksum, row.original_checksum),
                    ("fp-thumb", "fp-med", "fp-med", "fp-original"),
                )
                self.assertIn("thumb", asset.versions)
                self.assertIn("medium", asset.versions)
                self.assertEqual(_url_for_tier(asset, row, "thumb"), "https://cvws.icloud-content.com/jpeg-thumb")
                self.assertEqual(_url_for_tier(asset, row, "display"), "https://cvws.icloud-content.com/jpeg-med")
                self.assertEqual(_url_for_tier(asset, row, "original"), "https://cvws.icloud-content.com/original")
                # The original keeps a name with its own extension, for the viewer and for export.
                self.assertEqual(asset.versions["original"]["filename"].upper(), filename.rsplit(".", 1)[0].upper() + ext)

    def test_real_videos_keep_their_type_and_posters(self) -> None:
        for uti in ("com.apple.quicktime-movie", "public.mpeg-4"):
            with self.subTest(uti=uti):
                asset = _asset("Clip.MOV", uti, video=True)
                row = records_mod._asset_to_row(asset, "PrimarySync")
                self.assertEqual(row.item_type, "video")
                self.assertTrue(row.media_kinds & records_mod.MEDIA_VIDEO)
                self.assertEqual(_url_for_tier(asset, row, "thumb"), "https://cvws.icloud-content.com/jpeg-thumb")
                self.assertEqual(_url_for_tier(asset, row, "video"), "https://cvws.icloud-content.com/vid-med")


if __name__ == "__main__":
    unittest.main()
