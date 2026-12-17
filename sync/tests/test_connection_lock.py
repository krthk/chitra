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


def _holds_lock(expr: ast.expr) -> bool:
    """``with x._lock:`` or ``with x._write() as cur:``."""
    if isinstance(expr, ast.Call):
        expr = expr.func
        return isinstance(expr, ast.Attribute) and expr.attr == "_write"
    return isinstance(expr, ast.Attribute) and expr.attr == "_lock"


def _is_shared_conn(node: ast.AST, in_db_module: bool) -> bool:
    if not (isinstance(node, ast.Attribute) and node.attr == "_conn"):
        return False
    owner = node.value
    if in_db_module and isinstance(owner, ast.Name) and owner.id == "self":
        return True
    # A server's database (``srv.db``, ``self.server.db``): its threads may be running.
    # A bare SyncDatabase in a single-threaded test is not shared.
    return isinstance(owner, ast.Attribute) and owner.attr == "db"


def unlocked_uses(path: Path) -> list[str]:
    in_db_module = path == SOURCES / "db.py"
    found: list[str] = []

    def visit(node: ast.AST, locked: bool, function: str) -> None:
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            function = node.name
        if isinstance(node, ast.With):
            locked = locked or any(_holds_lock(item.context_expr) for item in node.items)
        # SyncDatabase.__init__ sets the connection up before any thread can see it.
        if _is_shared_conn(node, in_db_module) and not locked and function != "__init__":
            found.append(f"{path.relative_to(TESTS.parent)}:{node.lineno}")
        for child in ast.iter_child_nodes(node):
            visit(child, locked, function)

    visit(ast.parse(path.read_text(), str(path)), False, "")
    return found


class ConnectionLockTests(unittest.TestCase):
    def test_the_shared_connection_is_only_used_under_its_lock(self) -> None:
        files = sorted(SOURCES.glob("*.py")) + sorted(TESTS.glob("*.py"))
        self.assertIn(SOURCES / "db.py", files)
        self.assertEqual([use for path in files for use in unlocked_uses(path)], [])


if __name__ == "__main__":
    unittest.main()
