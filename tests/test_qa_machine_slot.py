"""The slots that builds and tests in every checkout on a machine share (scripts/machine_slot.py)."""
import os
from pathlib import Path
import select
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import machine_slot  # noqa: E402
import qa  # noqa: E402

GB = 1024
HANG_GUARD = 60

# The whole program, on a folder of the test's own: the machine's real slots may all be taken, one
# of them by the run this test is in. Four slots, and as many compilers at once as the test says.
PROGRAM = """
import sys
sys.path.insert(0, sys.argv.pop(1))
import machine_slot
folder, limit = sys.argv.pop(1), int(sys.argv.pop(1))
machine_slot.POLL_SECONDS = 0.01
machine_slot.slot_folder = lambda: folder or None
machine_slot.os.cpu_count = lambda: 8
machine_slot.compile_limit = lambda *_: limit
sys.exit(machine_slot.main())
"""


def program(folder, limit, *command):
    return [sys.executable, "-c", PROGRAM, str(ROOT / "scripts"), folder, str(limit), *command]


class MachineSlotTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.folder = temp.name

    def compiler(self, limit):
        """Stands in for one: says when it runs, and runs until its input closes."""
        process = subprocess.Popen(program(self.folder, limit, "sh", "-c", "echo in; read line"),
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.addCleanup(process.communicate)
        self.addCleanup(process.kill)
        return process

    def waits(self, process):
        """Queued: it holds the door and got no slot, however often it looked."""
        door = os.path.join(self.folder, "compile.door")
        deadline = time.monotonic() + HANG_GUARD
        while (fd := machine_slot.try_lock(door)) is not None:
            os.close(fd)
            self.assertLess(time.monotonic(), deadline, "it never came to the door")
            time.sleep(0.01)
        return not select.select([process.stdout], [], [], 0.2)[0]

    def test_the_limit_counts_running_compilers_at_full_size(self):
        limit = machine_slot.compile_limit
        self.assertEqual(limit(available=20 * GB, compilers=0, cpus=24), 10)
        # Ten that have just started leave the memory looking free: there is still room for ten in all.
        self.assertEqual(limit(available=19 * GB, compilers=1 * GB, cpus=24), 10)
        self.assertEqual(limit(available=5 * GB, compilers=15 * GB, cpus=24), 10)

    def test_the_limit_leaves_half_the_cpus_and_never_stops_every_build(self):
        self.assertEqual(machine_slot.compile_limit(available=100 * GB, compilers=0, cpus=24), 12)
        self.assertEqual(machine_slot.compile_limit(available=0, compilers=0, cpus=24), 1)
        self.assertEqual(machine_slot.compile_limit(available=100 * GB, compilers=0, cpus=1), 1)

    def test_only_compilers_that_hold_a_slot_are_credited(self):
        def process(pid, name, score, mb):
            folder = Path(self.folder, str(pid))
            folder.mkdir()
            (folder / "comm").write_text(name + "\n")
            (folder / "oom_score_adj").write_text(score + "\n")
            (folder / "statm").write_text(f"0 {mb * 1024 * 1024 // os.sysconf('SC_PAGE_SIZE')} 0\n")
        process(1, "cc1plus", machine_slot.OOM_SCORE, 700)
        process(2, "cc1plus", "200", 5000)  # another project's, or an older checkout's
        process(3, "chrome", "300", 5000)
        self.assertEqual(machine_slot.compilers_mb(self.folder), 700)

    def test_one_more_than_the_limit_waits_and_a_killed_holder_frees_its_slot(self):
        first, second = self.compiler(2), self.compiler(2)
        self.assertEqual([first.stdout.readline(), second.stdout.readline()], ["in\n", "in\n"])
        third = self.compiler(2)
        self.assertTrue(self.waits(third), "two of four slots are held, and the limit is two")
        first.send_signal(signal.SIGKILL)
        self.assertEqual(third.stdout.readline(), "in\n")

    def test_the_command_runs_with_its_own_exit_code(self):
        for tests in ([], ["--tests"]):
            for folder in (self.folder, ""):
                code = subprocess.run(program(folder, 1, *tests, "sh", "-c", "exit 7"), timeout=HANG_GUARD).returncode
                self.assertEqual(code, 7)

    def test_ci_never_waits(self):
        with patch.dict(os.environ, CI="true"):
            self.assertIsNone(machine_slot.slot_folder())


class SharedMachineTests(unittest.TestCase):
    def test_every_qa_tree_waits_for_slots(self):
        launcher = qa.compiler_launcher
        slot = "/repo/scripts/machine_slot.py"
        # The preprocessor too: ccache runs it on its own first, and dozens at once also fill the memory.
        self.assertEqual(launcher("/slots", "/bin/ccache", Path("/repo")),
                         f"env;CCACHE_PREFIX={slot};CCACHE_PREFIX_CPP={slot};/bin/ccache")
        self.assertEqual(launcher("/slots", None, Path("/repo")), slot)
        self.assertEqual(launcher("/slots", "/bin/ccache", Path("/my repo")), "/my repo/scripts/machine_slot.py;/bin/ccache")

    def test_ci_builds_are_left_alone(self):
        self.assertEqual(qa.compiler_launcher(None, "/bin/ccache", Path("/repo")), "/bin/ccache")
        self.assertIsNone(qa.compiler_launcher(None, None, Path("/repo")))

    def test_qa_builds_use_the_users_ccache(self):
        settings = {"cache_dir": "/cache/ccache\n", "max_size": "9.0 GiB\n"}
        with patch.object(qa.subprocess, "check_output", side_effect=lambda command, **_: settings[command[-1]]):
            self.assertEqual(qa.users_ccache("/bin/ccache"), {
                "CCACHE_DIR": "/cache/ccache", "CCACHE_MAXSIZE": "9.0 GiB", "CCACHE_NOHASHDIR": "1"})


if __name__ == "__main__":
    unittest.main()
