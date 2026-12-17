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


def unlocked_uses(path: Path) -> list[str]:
    in_db_module = path == SOURCES / "db.py"
    found: list[str] = []

    def visit(node: ast.AST, locked: frozenset[str], function: str) -> None:
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda)):
            # A function defined under a lock may run after the lock is released.
            function, locked = getattr(node, "name", "<lambda>"), frozenset()
        if isinstance(node, ast.With):
            locked |= {db for item in node.items if (db := _locked_database(item.context_expr))}
        database = _shared_conn_database(node, in_db_module)
        # SyncDatabase.__init__ sets its connection up before any thread can see it.
        setup = in_db_module and database == "self" and function == "__init__"
        if database and database not in locked and not setup:
            found.append(f"{path.relative_to(TESTS.parent)}:{node.lineno}")
        for child in ast.iter_child_nodes(node):
            visit(child, locked, function)

    visit(ast.parse(path.read_text(), str(path)), frozenset(), "")
    return found


class ConnectionLockTests(unittest.TestCase):
    def test_the_shared_connection_is_only_used_under_its_lock(self) -> None:
        files = sorted(SOURCES.glob("*.py")) + sorted(TESTS.glob("*.py"))
        self.assertIn(SOURCES / "db.py", files)
        self.assertEqual([use for path in files for use in unlocked_uses(path)], [])


if __name__ == "__main__":
    unittest.main()
