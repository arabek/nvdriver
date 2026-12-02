#!/usr/bin/env python3
"""Offline tests for gpu_engine_hal_bindings_correction, gpu_engine_call_tree,
gpu_firmware_trace_map, gpu_firmware_probe_prefixes, and gpu_perf_kcore_bytes.
"""
import contextlib
import importlib.util
import io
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


class EngineAnalysisAndKcoreToolsTest(unittest.TestCase):
    def test_all_five_tools_are_import_safe(self):
        for rel in (
            "tools/gpu_engine_hal_bindings_correction.py",
            "tools/gpu_engine_call_tree.py",
            "tools/gpu_firmware_trace_map.py",
            "tools/gpu_firmware_probe_prefixes.py",
            "tools/gpu_perf_kcore_bytes.py",
        ):
            mod = _load(Path(rel).stem, rel)
            self.assertTrue(callable(mod.main))

    def test_hal_bindings_correction_check_passes_under_O(self):
        mod = _load("gpu_engine_hal_bindings_correction", "tools/gpu_engine_hal_bindings_correction.py")
        with contextlib.redirect_stdout(io.StringIO()):
            mod.main(["--check"])

    def test_call_tree_depth_and_export_dir_validation(self):
        mod = _load("gpu_engine_call_tree", "tools/gpu_engine_call_tree.py")
        with self.assertRaisesRegex(SystemExit, "--depth must be >= 0"):
            mod.main(["--depth", "-1"])
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaisesRegex(SystemExit, "decompiled export map not found"):
                mod.find_export_dir(Path(tmp))

    def test_kcore_bytes_missing_nvidia_module_line_fails_cleanly(self):
        mod = _load("gpu_perf_kcore_bytes", "tools/gpu_perf_kcore_bytes.py")
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            fake_ko = t / "nvidia.ko"
            fake_ko.write_bytes(b"not-elf")
            (t / "modules").write_text("ext4 1000 1 - Live 0xffffffffc0000000\n", encoding="utf-8")
            (t / "errors.txt").write_text("", encoding="utf-8")
            with mock.patch.dict(os.environ, {"NV_RS_NVIDIA_KO": str(fake_ko)}, clear=True):
                with self.assertRaisesRegex(SystemExit, "no valid nvidia module line"):
                    mod.main(["--cache", str(t), "--errors", str(t / "errors.txt"), "--output", str(t / "out.json")])

    def test_probe_prefixes_portable_nvidia_ko_discovery(self):
        mod = _load("gpu_firmware_probe_prefixes", "tools/gpu_firmware_probe_prefixes.py")
        with tempfile.TemporaryDirectory() as tmp:
            fake_ko = Path(tmp) / "nvidia.ko"
            fake_ko.write_bytes(b"bad")
            with mock.patch.dict(os.environ, {"NV_RS_NVIDIA_KO": str(fake_ko)}, clear=True):
                self.assertEqual(mod.find_nvidia_ko(), fake_ko)
                with self.assertRaisesRegex(SystemExit, "not a valid 64-bit"):
                    mod.main([])


if __name__ == "__main__":
    unittest.main()
