"""Exercise missing instrumentation at the real benchmark runner boundary."""
import importlib.machinery
import importlib.util
from pathlib import Path
from types import SimpleNamespace
import unittest
import tempfile
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[2]
loader = importlib.machinery.SourceFileLoader("bench_runner", str(ROOT / "bin/bench"))
spec = importlib.util.spec_from_loader(loader.name, loader)
runner = importlib.util.module_from_spec(spec)
loader.exec_module(runner)


class InstrumentationTests(unittest.TestCase):
    def side(self, name):
        return SimpleNamespace(name=name, app=Mock(read_bytes=Mock(return_value=b"not elf")))

    def test_each_build_uses_a_copy_with_a_fixed_cache_budget(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fixture = root / "fixture"
            (fixture / "data").mkdir(parents=True)
            (fixture / "cache").mkdir()
            original = "[ui]\nlanguage=en\n"
            (fixture / "data/settings.ini").write_text(original)
            with patch.object(runner, "ensure_fixture", return_value=(fixture, {"visible": 5})):
                for name in ("base", "head"):
                    side = runner.Side(name, root / "build", name)
                    side.prepare(root / "fixture-cache", root / "runs", 5, 1)
                    settings = (side.run_dir / "xdg-data/chitra/settings.ini").read_text()
                    self.assertIn(original, settings)
                    self.assertIn("[cache]\nlimit_gb=1000\n", settings)
                    config = (side.run_dir / "xdg-config/chitra/config.toml").read_text()
                    self.assertEqual(config, "[cache]\nlimit_gb = 1000\n")
                    env = runner.app_env(side.run_dir, "offscreen", "full", root / "out.json", 0)
                    self.assertEqual(env["CHITRA_CACHE_DISK_GUARD"], "0")
            self.assertEqual((fixture / "data/settings.ini").read_text(), original)

    def test_details_never_fail_the_bench(self):
        with tempfile.TemporaryDirectory() as tmp:
            side = SimpleNamespace(run_dir=Path(tmp), run=Mock(side_effect=RuntimeError("crashed")))
            samples, notes = {}, []
            self.assertEqual(runner.run_details(side, "offscreen", samples, notes), {})
            self.assertEqual(samples, {})
            self.assertEqual(notes, ["details: not measured: crashed"])
            # and a run that did work is not among the ones that are checked and compared
            side.run = Mock(return_value={"mode": "details", "error": "timed out", "startup": {}})
            runner.run_details(side, "offscreen", samples, notes)
            self.assertTrue(all(call.kwargs == {"keep": False} for call in side.run.call_args_list))

    def test_comparison_fails_when_head_has_no_callgrind_measurements(self):
        with patch.object(runner, "run_callgrind", return_value={}):
            with self.assertRaisesRegex(RuntimeError, "required callgrind measurements unavailable"):
                runner.run_static({"head": self.side("head")},
                                  SimpleNamespace(base_build_dir=Path("base"), idle_seconds=0), {}, [])

    def test_callgrind_uses_fair_thread_scheduling(self):
        # The hot-path setup pumps GUI events while a worker reads the catalog.
        # Valgrind's default unfair scheduler can starve that worker indefinitely.
        with tempfile.TemporaryDirectory() as tmp:
            side = runner.Side("head", Path(tmp), "head")
            side.hotpaths.touch()
            side.run_dir = Path(tmp)
            counts = {name: 100 for name in runner.benchlib.HOT_PATHS}
            with patch.object(runner.subprocess, "run", side_effect=[
                    SimpleNamespace(stdout="1"), SimpleNamespace(returncode=0)]
                    ) as run, patch.object(runner.benchlib, "callgrind_totals", return_value=counts):
                self.assertEqual(runner.run_callgrind(side, "/usr/bin/valgrind", []), counts)
            self.assertIn("--fair-sched=yes", run.call_args.args[0])

    def test_older_base_without_instrumentation_still_allows_head_measurements(self):
        head_counts = {name: 100 for name in runner.benchlib.HOT_PATHS}
        with patch.object(runner, "run_callgrind", side_effect=[{}, head_counts]):
            samples = {}
            runner.run_static({name: self.side(name) for name in ("base", "head")},
                              SimpleNamespace(base_build_dir=Path("base"), idle_seconds=0), samples, [])
        self.assertEqual(samples["viewer_decode_instructions"], {"base": [], "head": [100]})


if __name__ == "__main__":
    unittest.main()
