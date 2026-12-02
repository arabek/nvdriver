#!/usr/bin/env python3
"""Offline tests for analyze_mmiotrace, read_gpu_registers, summarize_native_hello,
run_guest, verify_rust_guest, and capture_original_init_kernel."""
from __future__ import annotations

import importlib.util
import json
import os
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def load_module(name: str, rel_path: str):
    path = ROOT / rel_path
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestAnalyzeMmiotrace(unittest.TestCase):
    def test_skips_corrupt_lines_and_handles_uppercase_find_and_empty_pattern(self) -> None:
        mod = load_module("analyze_mmiotrace", "tools/analyze_mmiotrace.py")
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            res = td_path / "resource"
            res.write_text(
                "0x00000000c0000000 0x00000000c0ffffff 0x0000000000040200\n"
                "corrupt line\n"
                "\n"
            )
            trace = td_path / "trace.txt"
            trace.write_text(
                "MARK 1.0 init\n"
                "R 4 1.1 1 0xc0000200 0x00000001 0x0 1\n"
                "W badwidth 1.2 1 0xc0000200 0xfffffffe 0x0 1\n"
                "W 4 1.3 1 0xc0000200 0xfffffffe 0x0 1\n"
            )
            summary = mod.summarize(trace, "0000:01:00.0", 4, resource_file=res)
            self.assertEqual(summary["phases"]["init"]["reads"]["PMC"], 1)
            self.assertEqual(summary["phases"]["init"]["writes"]["PMC"], 1)

            hits = mod.find(trace, "0000:01:00.0", "R:200 W:200:FFFFFFFE", resource_file=res)
            self.assertEqual(len(hits), 1)
            self.assertEqual(hits[0]["values"], ["00000001", "fffffffe"])

            with self.assertRaises(SystemExit):
                mod.find(trace, "0000:01:00.0", "   ", resource_file=res)

            out_file = td_path / "nested/out.json"
            rc = mod.main([str(trace), "--pci", "0000:01:00.0", "--resource-file", str(res),
                           "--out", str(out_file)])
            self.assertEqual(rc, 0)
            self.assertTrue(out_file.is_file())

            with self.assertRaises(SystemExit):
                mod.main([str(trace), "--pci", "0000:01:00.0", "--resource-file", str(res),
                          "--first-writes", "-1"])


class TestReadGpuRegisters(unittest.TestCase):
    def test_import_safe_and_missing_sysfs_handled(self) -> None:
        mod = load_module("read_gpu_registers", "tools/read_gpu_registers.py")
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            self.assertIsNone(mod.read_driver(d))
            self.assertIsNone(mod.read_power_state(d))
        with self.assertRaises(SystemExit) as ctx:
            mod.main(["--pci", "ffff:ff:ff.0"])
        self.assertIn("does not exist", str(ctx.exception))


class TestSummarizeNativeHello(unittest.TestCase):
    def test_rejects_malformed_capture_and_short_hex_cleanly(self) -> None:
        mod = load_module("summarize_native_hello", "tools/summarize_native_hello.py")
        with self.assertRaises(SystemExit):
            mod.word("abcd", 12)
        with self.assertRaises(SystemExit):
            mod.word("not-hex", 0)
        with self.assertRaises(SystemExit):
            mod.word(None, 0)

        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            bad = td_path / "bad.json"
            bad.write_text("{not json")
            with self.assertRaises(SystemExit) as ctx:
                mod.main([str(bad), str(td_path / "out.json")])
            self.assertIn("Rejected capture", str(ctx.exception))


class TestVmTools(unittest.TestCase):
    def test_run_guest_helpers(self) -> None:
        mod = load_module("run_guest", "tools/vm/run_guest.py")
        self.assertEqual(mod._decode_stream(None), "")
        self.assertEqual(mod._decode_stream(b"hello\xff"), "hello\ufffd")
        self.assertEqual(mod._decode_stream("already-str"), "already-str")
        self.assertEqual(mod._parse_ram_mb("1024"), "1024")
        for bad in ("", "0", "-5", "abc"):
            with self.assertRaises(SystemExit):
                mod._parse_ram_mb(bad)

    def test_verify_rust_guest_symbol_matching(self) -> None:
        mod = load_module("verify_rust_guest", "tools/vm/verify_rust_guest.py")
        self.assertTrue(mod.has_defined_symbol("0000000000000000 T vm_rust_backing\n", "vm_rust_backing"))
        self.assertFalse(mod.has_defined_symbol("0000000000000000 T my_vm_rust_backing_helper\n", "vm_rust_backing"))


class TestCaptureOriginalInitKernel(unittest.TestCase):
    def test_import_safe_and_validates_args(self) -> None:
        mod = load_module("capture_original_init_kernel", "tools/capture_original_init_kernel.py")
        self.assertIsNotNone(mod.live_identity(os.getpid()))
        self.assertIsNone(mod.live_identity(999_999_999))
        with self.assertRaises(SystemExit):
            mod.main(["--pid", "0", "--output", "/tmp/unused"])
        with self.assertRaises(SystemExit):
            mod.main(["--pid", str(os.getpid()), "--output", "/tmp/unused", "--timeout", "0"])


if __name__ == "__main__":
    unittest.main()
