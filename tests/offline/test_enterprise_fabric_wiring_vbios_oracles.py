#!/usr/bin/env python3
"""Offline tests for oracle_{enterprise_subsystems,fabric_sriov,live_runtime_wiring,vbios_inforom_tegra}.py."""
from __future__ import annotations

import json
import pathlib
import subprocess
import sys
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


class StandaloneOraclesOfflineTests(unittest.TestCase):
    def test_help_works_without_unicorn(self) -> None:
        for rel in (
            "tools/oracle_enterprise_subsystems.py",
            "tools/oracle_fabric_sriov.py",
            "tools/oracle_live_runtime_wiring.py",
            "tools/oracle_vbios_inforom_tegra.py",
        ):
            proc = subprocess.run(
                [sys.executable, "-O", str(ROOT / rel), "--help"],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc.returncode, 0, f"{rel} --help failed: {proc.stderr}")

    def test_live_runtime_wiring_offline_e2e_checks(self) -> None:
        proc = subprocess.run(
            [
                sys.executable,
                "-O",
                str(ROOT / "tools/oracle_live_runtime_wiring.py"),
                "--check-offline",
                "--json",
            ],
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        payload = json.loads(proc.stdout)
        self.assertTrue(payload["passed"], payload)
        self.assertEqual(payload["passed_count"], 10)
        self.assertEqual(payload["total"], 10)

    def test_enterprise_subsystems_aes256_gcm_offline(self) -> None:
        proc = subprocess.run(
            [
                sys.executable,
                "-O",
                str(ROOT / "tools/oracle_enterprise_subsystems.py"),
                "--check-offline",
            ],
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        payload = json.loads(proc.stdout)
        self.assertTrue(payload["passed"], payload)
        self.assertEqual(payload["passed_count"], 1)

    def test_vbios_inforom_tegra_offline(self) -> None:
        proc = subprocess.run(
            [
                sys.executable,
                "-O",
                str(ROOT / "tools/oracle_vbios_inforom_tegra.py"),
                "--check-offline",
                "--json",
            ],
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        payload = json.loads(proc.stdout)
        self.assertTrue(payload["all_passed"], payload)
        self.assertEqual(payload["passed"], 1)


if __name__ == "__main__":
    unittest.main()
