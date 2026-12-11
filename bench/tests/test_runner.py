"""Exercise missing instrumentation at the real benchmark runner boundary."""
import importlib.machinery
import importlib.util
from pathlib import Path
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[2]
loader = importlib.machinery.SourceFileLoader("bench_runner", str(ROOT / "bin/bench"))
spec = importlib.util.spec_from_loader(loader.name, loader)
runner = importlib.util.module_from_spec(spec)
loader.exec_module(runner)


class InstrumentationTests(unittest.TestCase):
    def side(self, name):
        return SimpleNamespace(name=name, app=Mock(read_bytes=Mock(return_value=b"not elf")))

    def test_comparison_fails_when_head_has_no_callgrind_measurements(self):
        with patch.object(runner, "run_callgrind", return_value={}):
            with self.assertRaisesRegex(RuntimeError, "required callgrind measurements unavailable"):
                runner.run_static({"head": self.side("head")},
                                  SimpleNamespace(base_build_dir=Path("base"), idle_seconds=0), {}, [])

    def test_older_base_without_instrumentation_still_allows_head_measurements(self):
        head_counts = {name: 100 for name in runner.benchlib.HOT_PATHS}
        with patch.object(runner, "run_callgrind", side_effect=[{}, head_counts]):
            samples = {}
            runner.run_static({name: self.side(name) for name in ("base", "head")},
                              SimpleNamespace(base_build_dir=Path("base"), idle_seconds=0), samples, [])
        self.assertEqual(samples["viewer_decode_instructions"], {"base": [], "head": [100]})


if __name__ == "__main__":
    unittest.main()
