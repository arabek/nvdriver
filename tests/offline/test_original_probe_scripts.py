#!/usr/bin/env python3
"""Offline tests for the six probe_original_*.py control-node probe scripts."""
import importlib.util
import os
from pathlib import Path
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
SCRIPTS = [
    "tools/probe_original_clients.py",
    "tools/probe_original_control_copies.py",
    "tools/probe_original_null_control.py",
    "tools/probe_original_software_controls.py",
    "tools/probe_original_software_controls_followup.py",
    "tools/probe_original_software_controls_replay.py",
]


def _load(name: str, rel: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel)
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(mod)
    return mod


class OriginalProbeScriptsTest(unittest.TestCase):
    def test_all_probe_scripts_import_cleanly_without_opening_devices(self):
        with mock.patch("os.open", side_effect=AssertionError("must not open devices on import")):
            for idx, rel in enumerate(SCRIPTS):
                mod = _load(f"probe_mod_{idx}", rel)
                self.assertTrue(callable(mod.main), rel)

    def test_module_version_fallback_returns_unloaded_when_missing(self):
        clients = _load("probe_clients_ver", "tools/probe_original_clients.py")
        self.assertEqual(clients._read_module_version("nonexistent_nv_module_xyz"), "unloaded")

        sw = _load("probe_sw_ver", "tools/probe_original_software_controls.py")
        with mock.patch("pathlib.Path.read_text", side_effect=FileNotFoundError):
            self.assertEqual(sw._read_module_version("/dev/nvidia-rsctl"), "unloaded")

    def test_replay_rejects_unrecognized_device_node_and_finds_modinfo(self):
        replay = _load("probe_replay", "tools/probe_original_software_controls_replay.py")
        with mock.patch.dict(os.environ, {"NV_RS_NODE": "/dev/bogus"}):
            with self.assertRaisesRegex(SystemExit, "Explicit original or isolated Rust node required"):
                replay.main()
        with mock.patch("shutil.which", return_value=None):
            found = replay._find_modinfo()
            self.assertTrue(found.endswith("modinfo"))


if __name__ == "__main__":
    unittest.main()
