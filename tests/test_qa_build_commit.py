"""cmake/BuildCommit.cmake: the commit a build names, from a checkout and from an exported tree."""
from pathlib import Path
import io
import os
import re
import shutil
import subprocess
import tarfile
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
FILES = [".gitattributes", "cmake/BuildCommit.cmake", "cmake/commit.txt"]


@unittest.skipUnless(shutil.which("cmake"), "needs cmake")
class BuildCommitTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.dir = Path(temp.name)

    def build_commit(self, tree):
        script = self.dir / "print.cmake"
        script.write_text(f'include("{ROOT}/cmake/BuildCommit.cmake")\n'
                          f'chitra_build_commit(commit "{tree}")\nmessage("commit=${{commit}}")\n')
        out = subprocess.run(["cmake", "-P", str(script)], capture_output=True, text=True, check=True)
        return re.search(r"^commit=(.*)$", out.stderr, re.M)[1]

    @unittest.skipUnless(shutil.which("git"), "needs git")
    def test_an_exported_tree_names_the_commit_its_checkout_names(self):
        if "$Format" not in (ROOT / "cmake/commit.txt").read_text():
            self.skipTest("this source is an exported tree itself")
        repo, export = self.dir / "repo", self.dir / "export"
        for name in FILES:
            (repo / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / name, repo / name)
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        env |= {"GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_SYSTEM": os.devnull}

        def git(*args):
            return subprocess.run(["git", "-C", str(repo), "-c", "user.name=Test", "-c", "user.email=test@example.com",
                                   *args], capture_output=True, check=True, env=env).stdout

        git("init", "-q")
        git("add", ".")
        git("commit", "-q", "-m", "test")
        head = git("rev-parse", "HEAD").decode().strip()
        with tarfile.open(fileobj=io.BytesIO(git("archive", "--format=tar", "HEAD"))) as tar:
            tar.extractall(export, filter="data")

        self.assertEqual(self.build_commit(repo), head[:12])
        self.assertEqual(self.build_commit(export), head[:12])

    def test_a_tree_that_does_not_say_has_no_commit(self):
        self.assertEqual(self.build_commit(self.dir), "")
        (self.dir / "cmake").mkdir()
        (self.dir / "cmake/commit.txt").write_text("$Format:%H$\n")  # copied, not exported
        self.assertEqual(self.build_commit(self.dir), "")


if __name__ == "__main__":
    unittest.main()
