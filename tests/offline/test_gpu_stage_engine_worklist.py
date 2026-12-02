import importlib.util
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/gpu_stage_engine_worklist.py"


def _load_mod():
    spec = importlib.util.spec_from_file_location("gpu_stage_engine_worklist_test", SCRIPT)
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(mod)
    return mod


class TestGpuStageEngineWorklist(unittest.TestCase):
    def test_imports_cleanly_without_side_effects(self):
        mod = _load_mod()
        self.assertTrue(callable(mod.main))

    def test_wrapper_slot_decoder_via_objdump(self):
        mod = _load_mod()
        # mov rax, [rax + 0x30] -> 0x30
        self.assertEqual(mod._wrapper_slot_from_bytes(bytes.fromhex("488b4030"), 4), 0x30)
        # mov rax, [rax + 0x80] -> 0x80
        self.assertEqual(mod._wrapper_slot_from_bytes(bytes.fromhex("488b8080000000"), 7), 0x80)
        # mov rax, [rax] (no displacement) -> None
        self.assertIsNone(mod._wrapper_slot_from_bytes(bytes.fromhex("488b00"), 3))
        # > 48 bytes -> None
        self.assertIsNone(mod._wrapper_slot_from_bytes(bytes.fromhex("488b4030"), 49))

    def test_missing_rm_object_fails_cleanly_without_touching_output(self):
        mod = _load_mod()
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "worklist.json"
            out.write_text('{"sentinel": true}\n')
            with self.assertRaises(SystemExit) as cm:
                mod.main(["--rm-object", str(Path(td) / "missing.o"), "--output", str(out)])
            self.assertIn("Missing 580.178.04 nv-kernel.o_binary", str(cm.exception))
            self.assertEqual(out.read_text(), '{"sentinel": true}\n')

    def test_live_check_matches_checked_in_report_under_python_O(self):
        mod = _load_mod()
        rm_obj = mod._discover_rm_object()
        if not rm_obj.is_file():
            self.skipTest("nv-kernel.o_binary not installed")
        proc = subprocess.run(
            [sys.executable, "-O", str(SCRIPT), "--check"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("class-vtable", proc.stdout)


if __name__ == "__main__":
    unittest.main()
