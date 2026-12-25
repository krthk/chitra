"""Playing a video prints nothing about the clip (#479): the real binary, offscreen, plays a CC0
clip of the sample library. Only the process's stderr can tell, since ffmpeg writes to it itself."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

BINARY = os.environ.get("CHITRA_BINARY", "")

# The video of the sample library (fixtures/cc0/005-paris-sunset-video.mp4), as `chitra show` names it.
SHOW_VIDEO = "chitra:show/icloud%7Cdemo-005"
# ffmpeg's dump of a file it opens; its metadata (creation time, location) is indented under it.
DUMP = ("Input #", "Metadata:", "Duration:", "Stream #")


@unittest.skipUnless(BINARY and Path(BINARY).is_file(), "CHITRA_BINARY not set (run through ctest)")
class VideoOutputTests(unittest.TestCase):
    def play(self, **extra_env) -> str:
        """Launches Chitra on the sample library with the video open; returns its stderr."""
        sample = Path(BINARY).parent / "demo"
        with tempfile.TemporaryDirectory(prefix="chitra-video-test-") as temp:
            root = Path(temp)
            # Where --demo would put them, but as the real library of a disposable home.
            (root / "data/chitra").mkdir(parents=True)
            shutil.copy(sample / "catalog.db", root / "data/chitra/catalog.db")
            shutil.copytree(sample / "media", root / "cache/chitra/demo")
            keep = {k: v for k, v in os.environ.items()
                    if k in ("PATH", "LANG", "LC_ALL") or k.startswith(("ASAN_", "UBSAN_"))}
            env = {**keep,
                   "HOME": temp,
                   "XDG_DATA_HOME": str(root / "data"),
                   "XDG_CACHE_HOME": str(root / "cache"),
                   "XDG_CONFIG_HOME": str(root / "config"),
                   "XDG_RUNTIME_DIR": temp,
                   # No bus: a running Chitra can't be reached.
                   "DBUS_SESSION_BUS_ADDRESS": f"unix:path={temp}/no-bus",
                   "CHITRA_SYNC_BIN": "/usr/bin/false",
                   # Or the app would get search ready, and go on with it after it has quit (#641),
                   # in a home that is deleted by then.
                   "CHITRA_SEARCH_INDEX": "manual",
                   "CHITRA_VIDEOS_START_MUTED": "1",
                   "QT_QPA_PLATFORM": "offscreen",
                   "QT_QUICK_BACKEND": "software",
                   "OMARCHY_LOOK_SCREENSHOT": str(root / "shot.png"),
                   # Long enough for the player to open the clip.
                   "OMARCHY_LOOK_DELAY_MS": "3000",
                   **extra_env}
            result = subprocess.run([BINARY, SHOW_VIDEO], env=env, capture_output=True, text=True,
                                    errors="replace", timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stderr

    def test_playing_a_video_keeps_its_metadata_out_of_stderr(self):
        stderr = self.play()
        for marker in DUMP:
            self.assertNotIn(marker, stderr)

    def test_logging_rules_bring_the_dump_back(self):
        """Control: the same launch does open the clip, so the test above isn't silent for want of
        a video. It is also how to see the dump again when debugging."""
        stderr = self.play(QT_LOGGING_RULES="qt.multimedia.ffmpeg.mediadataholder.info=true")
        for marker in DUMP:
            self.assertIn(marker, stderr)


if __name__ == "__main__":
    unittest.main()
