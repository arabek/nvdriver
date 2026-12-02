#!/usr/bin/env python3
"""Offline unit tests for tools/{dual_gpu_parity.py,gpu_binding.py,run_stage8b.sh}."""

from __future__ import annotations

import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

import dual_gpu_parity  # noqa: E402
import gpu_binding  # noqa: E402


class DualGpuParityTests(unittest.TestCase):
    def test_dmesg_timestamp_and_filter(self) -> None:
        sample = "\n".join([
            "[   10.500000] nvidia_rs: old line",
            "[   12.250000] unrelated kernel line",
            "[  100.125000] nvidia_rs: 0000:b3:00.0 4752001a 00000000",
            "[  101.000000] pci 0000:b3:00.0: unbound",
        ])
        self.assertEqual(dual_gpu_parity.last_dmesg_timestamp(sample), 101.0)
        filtered = dual_gpu_parity.filter_dmesg_since(sample, 12.25, "0000:b3:00.0")
        self.assertNotIn("old line", filtered)
        self.assertNotIn("unrelated", filtered)
        self.assertIn("4752001a 00000000", filtered)
        self.assertIn("unbound", filtered)

    def test_parse_last_json_skips_trailing_braced_noise(self) -> None:
        stdout = "\n".join([
            "starting test",
            '{"passed": true, "digest": "abc"}',
            "{non-json diagnostic line}",
        ])
        self.assertEqual(dual_gpu_parity.parse_last_json(stdout), {"passed": True, "digest": "abc"})

    def test_has_new_oops_taint(self) -> None:
        self.assertFalse(dual_gpu_parity.has_new_oops_taint(12288, 12288))
        self.assertTrue(dual_gpu_parity.has_new_oops_taint(12288, 12288 | (1 << 7)))
        # Pre-existing oops bit does not falsely count as a new oops.
        self.assertFalse(dual_gpu_parity.has_new_oops_taint(1 << 7, 1 << 7))


class GpuBindingTests(unittest.TestCase):
    def test_normalize_bdf_and_domain_isolation(self) -> None:
        self.assertEqual(gpu_binding.normalize_bdf("00000000:1A:00.0"), "0000:1a:00.0")
        self.assertEqual(gpu_binding.normalize_bdf("0000:b3:00.0"), "0000:b3:00.0")
        self.assertEqual(gpu_binding.normalize_bdf("00010000:1a:00.0"), "10000:1a:00.0")
        self.assertNotEqual(
            gpu_binding.normalize_bdf("00010000:1a:00.0"),
            gpu_binding.normalize_bdf("0000:1a:00.0"),
        )
        self.assertIsNone(gpu_binding.normalize_bdf("not-a-bdf"))

    def test_parse_smi_row_handles_numeric_and_na(self) -> None:
        out = "\n".join([
            "00000000:1A:00.0, 0, Tesla V100-SXM2-32GB",
            "00000000:B3:00.0, [N/A], Tesla V100-SXM2-32GB",
            "00010000:1A:00.0, 512, Tesla V100-SXM2-32GB",
        ])
        row0 = gpu_binding.parse_smi_row(out, "0000:1a:00.0")
        self.assertEqual(row0["memory_used_mib"], 0)
        row_na = gpu_binding.parse_smi_row(out, "0000:b3:00.0")
        self.assertIsNone(row_na["memory_used_mib"])
        self.assertEqual(row_na["memory_used_raw"], "[N/A]")


class RunStage8bTests(unittest.TestCase):
    def test_shell_syntax_and_posix_awk_under_system_awk(self) -> None:
        subprocess.run(["sh", "-n", str(ROOT / "tools" / "run_stage8b.sh")], check=True)
        dmesg = "[   10.5] nvidia_rs: old\n[  100.25] nvidia_rs: new\n"
        ts_prog = 'END { if (match($0, /^\\[[ ]*[0-9]+\\.[0-9]+\\]/)) { s = substr($0, RSTART, RLENGTH); gsub(/[^0-9.]/, "", s); print s } else print 0 }'
        ts = subprocess.check_output(["awk", ts_prog], input=dmesg, text=True).strip()
        self.assertEqual(ts, "100.25")
        filt_prog = '{ if (match($0, /^\\[[ ]*[0-9]+\\.[0-9]+\\]/)) { s = substr($0, RSTART, RLENGTH); gsub(/[^0-9.]/, "", s); if ((s + 0) > (ts + 0)) print } }'
        filtered = subprocess.check_output(["awk", "-v", "ts=10.5", filt_prog], input=dmesg, text=True)
        self.assertEqual(filtered.strip(), "[  100.25] nvidia_rs: new")


if __name__ == "__main__":
    unittest.main()
