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

# Takes a slot in a folder of the test's own, says so, and holds it until its input closes.
HOLDER = """
import sys
sys.path.insert(0, sys.argv[1])
import machine_slot
machine_slot.POLL_SECONDS = 0.01
limit = int(sys.argv[4])
machine_slot.take_slot(sys.argv[2], "compile", int(sys.argv[3]), lambda: limit)
print("in", flush=True)
sys.stdin.read()
"""

# The whole program, on a folder of the test's own: the machine's real slots may all be taken, one
# of them by the run this test is in.
PROGRAM = """
import sys
sys.path.insert(0, sys.argv.pop(1))
import machine_slot
folder = sys.argv.pop(1)
machine_slot.slot_folder = lambda: folder or None
sys.exit(machine_slot.main())
"""


class MachineSlotTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.folder = temp.name

    def holder(self, slots, limit):
        process = subprocess.Popen([sys.executable, "-c", HOLDER, str(ROOT / "scripts"), self.folder,
                                    str(slots), str(limit)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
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

    def test_one_more_than_the_limit_waits_and_a_killed_holder_frees_its_slot(self):
        first, second = self.holder(4, 2), self.holder(4, 2)
        self.assertEqual([first.stdout.readline(), second.stdout.readline()], ["in\n", "in\n"])
        third = self.holder(4, 2)
        self.assertTrue(self.waits(third), "two of four slots are held, and the limit is two")
        first.send_signal(signal.SIGKILL)
        self.assertEqual(third.stdout.readline(), "in\n")

    def test_the_command_runs_with_its_own_exit_code(self):
        for tests in ([], ["--tests"]):
            for folder in (self.folder, ""):
                code = subprocess.run([sys.executable, "-c", PROGRAM, str(ROOT / "scripts"), folder, *tests,
                                       sys.executable, "-c", "exit(7)"], timeout=HANG_GUARD).returncode
                self.assertEqual(code, 7)

    def test_ci_never_waits(self):
        with patch.dict(os.environ, CI="true"):
            self.assertIsNone(machine_slot.slot_folder())


# The preprocessor too: ccache runs it on its own first, and dozens at once also fill the memory.
SLOTTED = dict.fromkeys(("CCACHE_PREFIX", "CCACHE_PREFIX_CPP"), "/repo/scripts/machine_slot.py")


class SharedMachineTests(unittest.TestCase):
    def ask(self, command, text):
        return {"cache_dir": "/cache/ccache\n", "max_size": "9.0 GiB\n"}[command[-1]]

    def test_qa_builds_wait_for_slots_and_use_the_users_ccache(self):
        with patch.object(qa.subprocess, "check_output", side_effect=self.ask), patch.dict(os.environ):
            os.environ.pop(qa.CONTAINER_FLAG, None)
            env = qa.share_machine({}, "/slots", "/usr/bin/ccache", Path("/repo"))
        self.assertEqual(env, {**SLOTTED, "CCACHE_DIR": "/cache/ccache",
                               "CCACHE_MAXSIZE": "9.0 GiB", "CCACHE_NOHASHDIR": "1"})

    def test_the_container_waits_too_but_keeps_its_own_ccache(self):
        with patch.dict(os.environ, {qa.CONTAINER_FLAG: "1"}):
            env = qa.share_machine({"CCACHE_DIR": "/c"}, "/slots", "/usr/bin/ccache", Path("/repo"))
        self.assertEqual(env, {**SLOTTED, "CCACHE_DIR": "/c"})

    def test_ci_builds_are_left_alone(self):
        self.assertEqual(qa.share_machine({}, None, "/usr/bin/ccache", Path("/repo")), {})


if __name__ == "__main__":
    unittest.main()
