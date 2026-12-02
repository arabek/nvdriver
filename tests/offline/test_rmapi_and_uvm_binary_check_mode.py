"""Offline regression tests for --check mode in RMAPI and UVM binary oracle checkers."""

from __future__ import annotations

import ast
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPTS = (
    "tools/check_rmapi_binary.py",
    "tools/check_rmapi_channel_binary.py",
    "tools/check_rmapi_memory_binary.py",
    "tools/check_uvm_gpu_ops_binary.py",
    "tools/check_uvm_gpu_ops2_binary.py",
)


def _load_verify_helper():
    path = ROOT / "tools/check_rmapi_binary.py"
    tree = ast.parse(path.read_text(), filename=str(path))
    func_node = next(
        n
        for n in tree.body
        if isinstance(n, ast.FunctionDef) and n.name == "_verify_or_write_oracle"
    )
    mod_ast = ast.Module(body=[func_node], type_ignores=[])
    ast.fix_missing_locations(mod_ast)
    ns: dict = {}
    exec(compile(mod_ast, str(path), "exec"), ns)
    return ns["_verify_or_write_oracle"]


class TestRmapiAndUvmBinaryCheckMode(unittest.TestCase):
    def test_main_functions_have_no_asserts_and_only_mkdir_in_write_branch(self):
        for rel in SCRIPTS:
            path = ROOT / rel
            tree = ast.parse(path.read_text(), filename=str(path))
            main_fn = next(
                (n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name == "main"),
                None,
            )
            self.assertIsNotNone(main_fn, f"Missing main() in {rel}")
            asserts = [n.lineno for n in ast.walk(main_fn) if isinstance(n, ast.Assert)]
            self.assertEqual(asserts, [], f"-O-elidable assert inside main() of {rel}: {asserts}")

            # Verify OUT.mkdir(...) is never called unconditionally at top level of main().
            for stmt in main_fn.body:
                if isinstance(stmt, ast.Expr) and isinstance(stmt.value, ast.Call):
                    func = stmt.value.func
                    if isinstance(func, ast.Attribute) and func.attr == "mkdir":
                        self.fail(f"Unconditional mkdir() in main() of {rel} line {stmt.lineno}")

    def test_verify_or_write_oracle_enforces_check_under_O_without_side_effects(self):
        fn = _load_verify_helper()
        with tempfile.TemporaryDirectory() as td:
            target = Path(td) / "nested" / "oracle.txt"
            # Missing target in --check mode raises SystemExit and does not create parent dirs.
            with self.assertRaises(SystemExit):
                fn(target, "hello\n", True, "oracle")
            self.assertFalse(target.parent.exists())

            # Write mode creates parent dirs and writes content.
            fn(target, "hello\n", False, "oracle")
            self.assertEqual(target.read_text(), "hello\n")

            # Exact match succeeds in --check mode.
            fn(target, "hello\n", True, "oracle")

            # Drift fails with SystemExit in --check mode without overwriting.
            with self.assertRaises(SystemExit):
                fn(target, "drifted\n", True, "oracle")
            self.assertEqual(target.read_text(), "hello\n")


if __name__ == "__main__":
    unittest.main()
