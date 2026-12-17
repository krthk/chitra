"""Every use of the sidecar's shared SQLite connection holds its lock.

The sync, download, upload and discovery threads share one ``sqlite3.Connection``,
``SyncDatabase._conn``, and take turns through ``SyncDatabase._lock``. Code that uses it
without the lock while those threads run shares their transaction and their error code:
a test that wrote through ``srv.db._conn`` while thumbnail downloads were still recording
cache entries failed with another thread's "no more rows available" (#262).
"""

from __future__ import annotations

import ast
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
SOURCES = TESTS.parent / "src" / "chitra_sync"


def _locked_database(expr: ast.expr) -> str | None:
    """The database whose lock ``with x._lock:`` or ``with x._write() as cur:`` holds: ``x``."""
    if isinstance(expr, ast.Call) and isinstance(expr.func, ast.Attribute) and expr.func.attr == "_write":
        return ast.unparse(expr.func.value)
    if isinstance(expr, ast.Attribute) and expr.attr == "_lock":
        return ast.unparse(expr.value)
    return None


def _shared_conn_database(node: ast.AST, in_db_module: bool) -> str | None:
    """The database ``x`` of a shared connection ``x._conn``, or None for any other node."""
    if not (isinstance(node, ast.Attribute) and node.attr == "_conn"):
        return None
    owner = node.value
    if in_db_module and isinstance(owner, ast.Name) and owner.id == "self":
        return "self"
    # A server's database (``srv.db``, ``self.server.db``): its threads may be running.
    # A bare SyncDatabase in a single-threaded test is not shared.
    if isinstance(owner, ast.Attribute) and owner.attr == "db":
        return ast.unparse(owner)
    return None


def unlocked_uses(source: str, *, db_module: bool = False) -> list[int]:
    """Lines that use a shared connection without holding that database's lock."""
    found: list[int] = []

    def visit(node: ast.AST, locked: frozenset[str], scope: str) -> None:
        if isinstance(node, ast.ClassDef):
            scope = f"{scope}.{node.name}"
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda)):
            # A function defined under a lock may run after the lock is released.
            scope, locked = f"{scope}.{getattr(node, 'name', '<lambda>')}", frozenset()
        if isinstance(node, ast.With):
            locked |= {db for item in node.items if (db := _locked_database(item.context_expr))}
        database = _shared_conn_database(node, db_module)
        # SyncDatabase.__init__ sets its connection up before any thread can see it.
        setup = db_module and database == "self" and scope == ".SyncDatabase.__init__"
        if database and database not in locked and not setup:
            found.append(node.lineno)
        for child in ast.iter_child_nodes(node):
            visit(child, locked, scope)

    visit(ast.parse(source), frozenset(), "")
    return found


class ConnectionLockTests(unittest.TestCase):
    def test_the_shared_connection_is_only_used_under_its_lock(self) -> None:
        files = sorted(SOURCES.glob("*.py")) + sorted(TESTS.glob("*.py"))
        self.assertIn(SOURCES / "db.py", files)
        uses = [f"{path.relative_to(TESTS.parent)}:{line}" for path in files
                for line in unlocked_uses(path.read_text(), db_module=path == SOURCES / "db.py")]
        self.assertEqual(uses, [])

    def test_the_check_reports_uses_outside_the_connections_own_lock(self) -> None:
        unlocked = {
            "no lock": "srv.db._conn.execute('x')",
            "another database's lock": "with other.db._lock:\n    srv.db._conn.execute('x')",
            "closure under the lock": "with srv.db._lock:\n    def later():\n        srv.db._conn.execute('x')",
            "async closure": "with srv.db._lock:\n    async def later():\n        srv.db._conn.execute('x')",
            "lambda under the lock": "with srv.db._lock:\n    later = lambda: srv.db._conn",
            "helper constructor": "class Helper:\n    def __init__(self, srv):\n        srv.db._conn.execute('x')",
        }
        for name, source in unlocked.items():
            with self.subTest(name):
                self.assertEqual(len(unlocked_uses(source)), 1)
        helper = "class Helper:\n    def __init__(self, db):\n        self._conn = db._conn\n        self._conn.execute('x')"
        self.assertEqual(unlocked_uses(helper, db_module=True), [3, 4])

    def test_the_check_accepts_the_lock_and_the_databases_own_setup(self) -> None:
        self.assertEqual(unlocked_uses("with srv.db._lock:\n    srv.db._conn.execute('x')"), [])
        self.assertEqual(unlocked_uses("with srv.db._write() as cur:\n    srv.db._conn.total_changes"), [])
        setup = "class SyncDatabase:\n    def __init__(self):\n        self._conn = connect()"
        self.assertEqual(unlocked_uses(setup, db_module=True), [])


if __name__ == "__main__":
    unittest.main()
