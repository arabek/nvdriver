#!/usr/bin/env python3
"""Offline tests for timer-timeout-build-product, check_original_live_timer_init,
gpu_label_live_engines, and gpu_engine_dispatch_sites.
"""
import contextlib
import hashlib
import importlib.util
import io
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


class BuildProductAndLiveTimerToolsTest(unittest.TestCase):
    def test_all_four_tools_are_import_safe(self):
        for rel in (
            "tools/timer-timeout-build-product.py",
            "tools/check_original_live_timer_init.py",
            "tools/gpu_label_live_engines.py",
            "tools/gpu_engine_dispatch_sites.py",
        ):
            mod = _load(Path(rel).stem.replace("-", "_"), rel)
            self.assertTrue(callable(mod.main))

    def test_build_product_cleans_up_tempfile_on_replace_failure(self):
        mod = _load("timer_timeout_build_product", "tools/timer-timeout-build-product.py")
        with tempfile.TemporaryDirectory() as tmp:
            receipt = Path(tmp) / "receipt.json"
            with (
                mock.patch.object(Path, "replace", side_effect=OSError("simulated failure")),
                self.assertRaises(OSError),
            ):
                mod.main(["--receipt", str(receipt)])
            self.assertEqual(list(Path(tmp).iterdir()), [])

    def test_live_timer_init_handles_empty_timeout_us_without_index_error(self):
        mod = _load("check_original_live_timer_init", "tools/check_original_live_timer_init.py")
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            perf_data = b"perf"
            (d / "perf.data").write_bytes(perf_data)
            sha = hashlib.sha256(perf_data).hexdigest()
            (d / "before.json").write_text(json.dumps({
                "sha256": "abc", "bindings": {}, "symbols": {"_nv059665rm": "0x1000"},
            }), encoding="utf-8")
            (d / "after.json").write_text(json.dumps({
                "sha256": "abc", "bindings": {}, "symbols": {"_nv059665rm": "0x1000"}, "perf_sha256": sha,
            }), encoding="utf-8")
            (d / "rea-capture.json").write_text(json.dumps({
                "structuredContent": {
                    "evidence_id": "test",
                    "limitations": [],
                    "normalized_result": {"exit": {"code": 0}, "frames": []},
                }
            }), encoding="utf-8")
            # One load sample with zero config samples -> timeout_us is [].
            (d / "perf-script.txt").write_text(
                "app 1/1 1.000000001: mem:0x1000:x: 1000 _nv059665rm ABI:2 DI:0x10000 SI:0x20000 DX:0x0\n",
                encoding="utf-8",
            )
            (d / "perf-dump.txt").write_text("", encoding="utf-8")
            with contextlib.redirect_stdout(io.StringIO()):
                rc = mod.main([str(d)])
            self.assertEqual(rc, 1)
            val = json.loads((d / "validation.json").read_text(encoding="utf-8"))
            self.assertFalse(val["checks"]["all_initial_configs_4s_os_timer_and_load_flags_zero"])

    def test_label_live_engines_rejects_bad_sha256_under_O(self):
        mod = _load("gpu_label_live_engines", "tools/gpu_label_live_engines.py")
        with tempfile.TemporaryDirectory() as tmp:
            fake = Path(tmp) / "nv-kernel.o_binary"
            fake.write_bytes(b"bad")
            with mock.patch.dict(os.environ, {"NV_RS_RM_OBJECT": str(fake)}, clear=True):
                with self.assertRaisesRegex(SystemExit, "sha256 mismatch"):
                    mod.main([])


if __name__ == "__main__":
    unittest.main()
