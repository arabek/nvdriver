#!/usr/bin/env python3
"""Offline tests for gpu_generate_clock_object_metadata,
gpu_generate_register_policy_oracle, gen_engine_set_tables,
timer-timeout-vgx-evidence, and timer-alarm-context-os-evidence.
"""
import contextlib
import importlib.util
import io
import os
from pathlib import Path
import shutil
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


class ClockRegisterPolicyAndTimerToolsTest(unittest.TestCase):
    def test_all_five_scripts_are_import_safe(self):
        for rel in (
            "tools/gpu_generate_clock_object_metadata.py",
            "tools/gpu_generate_register_policy_oracle.py",
            "tools/gen_engine_set_tables.py",
            "tools/timer-timeout-vgx-evidence.py",
            "tools/timer-alarm-context-os-evidence.py",
        ):
            mod = _load(Path(rel).stem.replace("-", "_"), rel)
            self.assertTrue(callable(mod.main))

    def test_gen_engine_set_tables_cli_and_rustfmt_and_number_under_O(self):
        mod = _load("gen_engine_set_tables", "tools/gen_engine_set_tables.py")
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as ctx:
                mod.main(["--unknown"])
            self.assertEqual(ctx.exception.code, 2)
        with self.assertRaisesRegex(SystemExit, "unexpected symbol name"):
            mod.number("bad_symbol")
        with mock.patch.dict(os.environ, {"RUSTFMT": "/custom/rustfmt"}, clear=True):
            self.assertEqual(mod.find_rustfmt(), "/custom/rustfmt")
        with tempfile.TemporaryDirectory() as tmp:
            fake = Path(tmp) / "bin/rustfmt"
            fake.parent.mkdir(parents=True)
            fake.write_text("", encoding="utf-8")
            with (
                mock.patch.dict(os.environ, {"CARGO_HOME": tmp}, clear=True),
                mock.patch.object(shutil, "which", return_value=None),
            ):
                self.assertEqual(mod.find_rustfmt(), str(fake))

    def test_rm_object_sha256_rejection_under_O(self):
        for rel in (
            "tools/gpu_generate_clock_object_metadata.py",
            "tools/gpu_generate_register_policy_oracle.py",
        ):
            mod = _load(Path(rel).stem, rel)
            with tempfile.TemporaryDirectory() as tmp:
                fake = Path(tmp) / "nv-kernel.o_binary"
                fake.write_bytes(b"corrupt")
                with mock.patch.dict(os.environ, {"NV_RS_RM_OBJECT": str(fake)}, clear=True):
                    self.assertEqual(mod.find_rm_object(), fake)
                    with self.assertRaisesRegex(SystemExit, "sha256 mismatch"):
                        mod.main(["--check"])

    def test_timer_evidence_portable_nvidia_ko_discovery(self):
        vgx = _load("timer_timeout_vgx_evidence", "tools/timer-timeout-vgx-evidence.py")
        alarm = _load("timer_alarm_context_os_evidence", "tools/timer-alarm-context-os-evidence.py")
        with tempfile.TemporaryDirectory() as tmp:
            fake_ko = Path(tmp) / "nvidia.ko"
            fake_ko.write_bytes(b"not-elf")
            with mock.patch.dict(os.environ, {"NV_RS_NVIDIA_KO": str(fake_ko)}, clear=True):
                self.assertEqual(vgx.find_nvidia_ko(), fake_ko)
                self.assertEqual(alarm.find_nvidia_ko(), fake_ko)
                with self.assertRaisesRegex(SystemExit, "not a valid 64-bit"):
                    alarm.main([])


if __name__ == "__main__":
    unittest.main()
