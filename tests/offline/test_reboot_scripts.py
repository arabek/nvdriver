#!/usr/bin/env python3
"""Offline syntax and argument-validation tests for tools/{post_reboot,emergency_reboot}.sh."""

from __future__ import annotations

import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
POST_REBOOT = ROOT / "tools" / "post_reboot.sh"
EMERGENCY_REBOOT = ROOT / "tools" / "emergency_reboot.sh"


class RebootScriptOfflineTests(unittest.TestCase):
    def test_posix_shell_syntax(self) -> None:
        subprocess.run(["sh", "-n", str(POST_REBOOT)], check=True)
        subprocess.run(["sh", "-n", str(EMERGENCY_REBOOT)], check=True)

    def test_post_reboot_rejects_unknown_or_extra_arguments(self) -> None:
        for argv in (["--first_open"], ["--first-open", "extra"], ["--bogus"]):
            proc = subprocess.run(
                ["sh", str(POST_REBOOT), *argv],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc.returncode, 2, (argv, proc.stdout, proc.stderr))
            self.assertIn("usage:", proc.stderr)

    def test_emergency_reboot_rejects_missing_or_unknown_mode(self) -> None:
        for argv in ([], ["--bogus"]):
            proc = subprocess.run(
                ["sh", str(EMERGENCY_REBOOT), *argv],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc.returncode, 2, (argv, proc.stdout, proc.stderr))


if __name__ == "__main__":
    unittest.main()
