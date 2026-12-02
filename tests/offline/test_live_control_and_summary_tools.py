#!/usr/bin/env python3
"""Offline tests for live_control_test, run_live_control,
summarize_original_dispatch, summarize_original_live_init, and
reconcile_native_fifo_live_bootstrap hardening.
"""
import importlib.util
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]


def _load(name: str, rel: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel)
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(mod)
    return mod


class LiveControlAndSummaryToolsTest(unittest.TestCase):
    def test_live_control_and_runner_import_cleanly_without_side_effects(self):
        live = _load("live_control_test", "tools/live_control_test.py")
        checks = []
        with self.assertRaises(RuntimeError):
            live.check(checks, "forced_fail", False)
        self.assertEqual(checks, [{"check": "forced_fail", "passed": False}])

        runner = _load("run_live_control", "tools/run_live_control.py")
        self.assertTrue(callable(runner.main))
        self.assertTrue(callable(runner.bindings))

    def test_summarize_dispatch_skips_malformed_kallsyms_and_creates_parent(self):
        mod = _load("summarize_original_dispatch", "tools/summarize_original_dispatch.py")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            syms = root / "kallsyms"
            syms.write_text("not_hex t bogus\n00000010 t _nv000001rm\n", encoding="utf-8")
            sites = root / "sites.json"
            sites.write_text(json.dumps({"sites": [{"runtime_ip": "0x1", "stage": "Load"}]}), encoding="utf-8")
            regs = root / "regs.txt"
            regs.write_text("fixture 1/2 1.000000001: mem:0x1:x: 1 ABI:2 AX:0x10 DI:0x2 SI:0x8 DX:0x0\n", encoding="utf-8")
            out = root / "nested" / "dir" / "out.json"
            rc = mod.main([str(regs), "--kallsyms", str(syms), "--sites", str(sites), "--output", str(out)])
            self.assertEqual(rc, 0)
            data = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(data["samples"], 1)
            self.assertEqual(data["events"][0]["callback"]["name"], "_nv000001rm")

    def test_summarize_live_init_reports_missing_frida_record_cleanly(self):
        mod = _load("summarize_original_live_init", "tools/summarize_original_live_init.py")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "rea-evidence-bundle.json").write_text(json.dumps({"records": []}), encoding="utf-8")
            (root / "overflow-aware-init-calls.txt").write_text("", encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, "no frida_session_status record"):
                mod.main([str(root)])

    def test_reconcile_fifo_bootstrap_is_importable_and_honors_env(self):
        mod = _load("reconcile_fifo", "tools/reconcile_native_fifo_live_bootstrap.py")
        with tempfile.TemporaryDirectory() as tmp:
            fake_obj = Path(tmp) / "nv-kernel.o_binary"
            fake_obj.write_bytes(b"")
            with mock.patch.dict(os.environ, {
                "NV_RS_ANALYSIS_ROOT": tmp,
                "NV_RS_RM_OBJECT": str(fake_obj),
            }):
                self.assertEqual(mod._resolve_analysis_root(), Path(tmp))
                self.assertEqual(mod._resolve_rm_object(Path(tmp)), fake_obj)


if __name__ == "__main__":
    unittest.main()
