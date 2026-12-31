"""The flake hunt runs what a change touched, fails on a failure and leaves no busy loop behind."""
import contextlib
import importlib.util
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("chitra_qa_hunt", ROOT / "scripts/qa_hunt.py")
hunt = importlib.util.module_from_spec(spec)
sys.modules["chitra_qa_hunt"] = hunt
spec.loader.exec_module(hunt)


def source(name, body):
    return f"""namespace {{
int helper() {{ return 0; }}
}} // namespace

class {name} : public Base {{
    Q_OBJECT

    struct Process {{
        void start() {{}}
    }};

private slots:
    void init() {{ setup(); }}

{body}
}};

CHITRA_TEST_CLASS({name})
"""


BODY = """    void first() {
        QVERIFY(true);
        QVERIFY(true);
    }

    // About the second.
    void second_data() {
        QTest::addColumn<int>("n");
        QTest::newRow("one") << 1;
    }

    void second() {
        QVERIFY(true);
    }"""


class SelectionTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        (self.root / "tests").mkdir()
        self.git("init", "-q")
        self.files = {"tests/chitra_tests_a.cpp": source("ATests", BODY),
                      "tests/ui_tests_b.cpp": source("BUiTests", BODY),
                      "tests/ui_tests_gestures.cpp": source("GestureUiTests", BODY),
                      "tests/single_instance_tests.cpp": source("SingleInstanceTests", BODY)}
        for path, text in self.files.items():
            (self.root / path).write_text(text)
        self.git("add", ".")
        self.git("commit", "-qm", "base")

    def git(self, *args):
        subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-c",
                        "commit.gpgsign=false", *args], cwd=self.root, check=True)

    def selected(self, path, old, new):
        (self.root / path).write_text(self.files[path].replace(old, new, 1))
        with contextlib.redirect_stdout(io.StringIO()):
            found = hunt.select_changed(self.root, "HEAD")
        (self.root / path).write_text(self.files[path])
        return [f"{binary} {name}::{function}" for binary, name, function in found]

    def test_an_added_function_selects_only_itself(self):
        self.assertEqual(self.selected("tests/chitra_tests_a.cpp", "    // About the second.",
                                       "    // New.\n    void added() {\n        QVERIFY(true);\n    }\n\n"
                                       "    // About the second."),
                         ["chitra_tests ATests::added"])

    def test_a_changed_or_deleted_line_selects_its_function(self):
        path = "tests/chitra_tests_a.cpp"
        for new in ("QVERIFY(true);\n        QCOMPARE(1, 1);", "QVERIFY(true);"):
            self.assertEqual(self.selected(path, "QVERIFY(true);\n        QVERIFY(true);", new),
                             ["chitra_tests ATests::first"])

    def test_changed_data_selects_the_function_it_feeds(self):
        self.assertEqual(self.selected("tests/chitra_tests_a.cpp", "<< 1;", "<< 2;"), ["chitra_tests ATests::second"])

    def test_changes_outside_test_functions_select_nothing(self):
        path = "tests/chitra_tests_a.cpp"
        for old, new in (("return 0", "return 1"), ("setup()", "teardown()"), ("About the", "All about the"),
                         ("void start() {}", "void start() { go(); }")):
            self.assertEqual(self.selected(path, old, new), [], old)

    def test_suites_map_to_their_binaries_and_gestures_are_left_alone(self):
        change = ("<< 1;", "<< 2;")
        self.assertEqual(self.selected("tests/ui_tests_b.cpp", *change), ["chitra_ui_tests BUiTests::second"])
        self.assertEqual(self.selected("tests/single_instance_tests.cpp", *change),
                         ["chitra_single_instance_tests SingleInstanceTests::second"])
        self.assertEqual(self.selected("tests/ui_tests_gestures.cpp", *change), [])

    def test_a_new_file_selects_all_of_its_functions(self):
        (self.root / "tests/chitra_tests_c.cpp").write_text(source("CTests", BODY))
        self.assertEqual([t[2] for t in hunt.select_changed(self.root, "HEAD")], ["first", "second"])

    def test_nothing_changed_is_a_pass(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            status = hunt.main(["--build", str(self.root), "--root", str(self.root), "--changed-against", "HEAD"])
        self.assertEqual((status, out.getvalue()), (0, "no test functions changed\n"))


FAKE = """#!{python}
import sys, time
from pathlib import Path
args = sys.argv[1:]
if args == ["-help"]:
    print("Test classes (give one as the first argument to run only it):\\n  FakeTests")
elif args[1] == "-functions":
    print("passes()\\nfails()\\nhangs()\\nskipped()")
else:
    with Path({log!r}).open("a") as log:
        log.write(args[1] + "\\n")
    if args[1] == "hangs":
        time.sleep(60)
    if args[1] == "fails" and Path({log!r}).read_text().split().count("fails") == 3:
        print("FAIL!  : FakeTests::fails() broke\\n   Loc: [fake.cpp(1)]")
        sys.exit(1)
    if args[1] == "skipped":
        print("SKIP   : FakeTests::initTestCase() no session bus")
    else:
        print("PASS   : FakeTests::" + args[1] + "(row)")
"""


def alive(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    return True


class RunTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.build = Path(temp.name)
        self.log = self.build / "runs.log"
        binary = self.build / "chitra_tests"
        binary.write_text(FAKE.format(python=sys.executable, log=str(self.log)))
        binary.chmod(0o755)

    def hunter(self, **kwargs):
        return hunt.Hunter(ROOT, self.build, **{"runs": 4, "budget": 60, **kwargs})

    def run_hunt(self, hunter, *functions):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            results = hunter.hunt([("chitra_tests", "FakeTests", f) for f in functions])
        self.assertEqual(bool(hunter.burners), not hunter.paced and any(r["attempted"] for r in results))
        self.assertEqual([pid for pid in hunter.burners if alive(pid)], [])
        return results, out.getvalue()

    def test_clean_runs_pass(self):
        results, _ = self.run_hunt(self.hunter(), "passes")
        self.assertEqual((results[0]["status"], results[0]["passed"]), ("PASS", 4))

    def test_a_skipped_fixture_is_not_a_pass(self):
        results, _ = self.run_hunt(self.hunter(), "skipped")
        self.assertEqual((results[0]["status"], results[0]["passed"], results[0]["attempted"]), ("SKIPPED", 0, 1))

    def test_a_failing_listing_is_an_error_not_an_empty_one(self):
        binary = self.build / "chitra_tests"
        binary.write_text(binary.read_text().replace('print("passes()', 'sys.exit("cannot list")\n    print("passes()'))
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()) as err:
            status = hunt.main(["--build", str(self.build), "FakeTests::passes"])
        self.assertEqual(status, 1)
        self.assertIn("chitra_tests FakeTests -functions`: exit 1", err.getvalue())
        self.assertIn("cannot list", err.getvalue())

    def test_a_busy_loop_ends_when_its_parent_is_not_the_one_named(self):
        # As if the hunter died before the loop started, and something else adopted it.
        loop = subprocess.run([sys.executable, "-c", hunt.BUSY_LOOP.format(parent=os.getpid() + 1)], timeout=30)
        self.assertEqual(loop.returncode, 0)

    def test_the_first_failure_ends_the_function(self):
        results, out = self.run_hunt(self.hunter(), "fails")
        self.assertEqual((results[0]["status"], results[0]["passed"], results[0]["attempted"]), ("FAIL", 2, 3))
        self.assertEqual(self.log.read_text().split(), ["fails"] * 3)
        self.assertIn("Loc: [fake.cpp(1)]", out)

    def test_a_hung_run_fails(self):
        results, out = self.run_hunt(self.hunter(run_timeout=0.5), "hangs")
        self.assertEqual(results[0]["status"], "FAIL")
        self.assertIn("timed out", out)

    def test_a_spent_budget_leaves_functions_not_run(self):
        results, _ = self.run_hunt(self.hunter(budget=0), "passes", "fails")
        self.assertEqual([r["status"] for r in results], ["NOT_RUN", "NOT_RUN"])
        self.assertFalse(self.log.exists())

    def test_a_budget_spent_midway_leaves_every_function_with_runs(self):
        hunter = self.hunter(runs=1000, cores=[min(os.sched_getaffinity(0))])
        run_binary = hunter.run_binary

        def count(*args, **kwargs):
            if len(self.log.read_text().split() if self.log.exists() else []) == 6:
                hunter.deadline = 0
            return run_binary(*args, **kwargs)
        hunter.run_binary = count
        results, _ = self.run_hunt(hunter, "passes", "passes2", "passes3")
        self.assertEqual([r["status"] for r in results], ["SHORT"] * 3)
        self.assertLessEqual(max(r["passed"] for r in results) - min(r["passed"] for r in results), 1)
        self.assertGreater(min(r["passed"] for r in results), 1)

    def test_the_paced_run_covers_every_window_test_once_and_no_other(self):
        ui = self.build / "chitra_ui_tests"
        ui.write_text((self.build / "chitra_tests").read_text().replace("import sys, time", "import os, sys, time")
                      .replace("log.write(args[1]", 'log.write(os.environ["CHITRA_TEST_PACE_MS"] + args[1]')
                      .replace('"  FakeTests")', '"  FakeTests\\n  GestureUiTests")')
                      .replace("fails()\\nhangs()\\nskipped()", "also()"))
        ui.chmod(0o755)
        with contextlib.redirect_stdout(io.StringIO()) as out:
            status = hunt.main(["--build", str(self.build), "--paced"])
        self.assertEqual(status, 0, out.getvalue())
        self.assertEqual(sorted(self.log.read_text().split()), [f"{hunt.PACE_MS}also", f"{hunt.PACE_MS}passes"])

    def test_the_command_line_exits_1_on_a_failure_or_an_unknown_function(self):
        for spec_, status in (("FakeTests::passes", 0), ("FakeTests::fails", 1), ("FakeTests::missing", 1)):
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(hunt.main(["--build", str(self.build), "--runs", "3", spec_]), status, spec_)


if __name__ == "__main__":
    unittest.main()
