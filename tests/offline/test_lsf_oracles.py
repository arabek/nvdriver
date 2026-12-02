import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPTS = [
    ("gpu_lsf_boot_descriptor_oracle", "tools/gpu_lsf_boot_descriptor_oracle.py"),
    ("gpu_lsf_entry_oracle", "tools/gpu_lsf_entry_oracle.py"),
    ("gpu_lsf_placement_oracle", "tools/gpu_lsf_placement_oracle.py"),
    ("gpu_lsf_whole_image_oracle", "tools/gpu_lsf_whole_image_oracle.py"),
]


def _load(name: str, rel: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel)
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(mod)
    return mod


class TestLsfOracles(unittest.TestCase):
    def test_all_four_import_cleanly_no_asserts_and_support_help(self):
        for name, rel in SCRIPTS:
            mod = _load(name, rel)
            self.assertTrue(callable(mod.main))
            src = (ROOT / rel).read_text()
            for line in src.splitlines():
                self.assertFalse(
                    line.lstrip().startswith("assert "),
                    f"{rel} still contains assert: {line}",
                )
            proc = subprocess.run(
                [sys.executable, "-O", str(ROOT / rel), "--help"],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("--rm-object", proc.stdout)
            self.assertIn("--check", proc.stdout)

    def test_retain_json_normalizes_checkout_paths_and_detects_real_drift_under_O(self):
        helper = _load("_lsf_oracle_elf_test", "tools/_lsf_oracle_elf.py")
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "lsf.json"
            existing = {
                "records": [
                    {
                        "engine": "FECS",
                        "image_file": "/home/geodd/nvidia-driver-rs/analysis/lsf-580/fecs-original-image.bin",
                        "layout_file": "/home/geodd/nvidia-driver-rs/analysis/lsf-580/fecs-original-layout.bin",
                        "image_sha256": "abc",
                    }
                ]
            }
            p.write_text(json.dumps(existing) + "\n")
            relocated = {
                "records": [
                    {
                        "engine": "FECS",
                        "image_file": "/other/checkout/analysis/lsf-580/fecs-original-image.bin",
                        "layout_file": "/other/checkout/analysis/lsf-580/fecs-original-layout.bin",
                        "image_sha256": "abc",
                    }
                ]
            }
            helper.retain_json(p, relocated, check=True)
            drifted = {
                "records": [
                    {
                        "engine": "FECS",
                        "image_file": "/other/checkout/analysis/lsf-580/fecs-original-image.bin",
                        "layout_file": "/other/checkout/analysis/lsf-580/fecs-original-layout.bin",
                        "image_sha256": "def",
                    }
                ]
            }
            with self.assertRaises(SystemExit):
                helper.retain_json(p, drifted, check=True)
            # Changing the repository-relative directory must be rejected even with matching basename.
            moved_dir = {
                "records": [
                    {
                        "engine": "FECS",
                        "image_file": "/other/checkout/analysis/other-dir/fecs-original-image.bin",
                        "layout_file": "/other/checkout/analysis/lsf-580/fecs-original-layout.bin",
                        "image_sha256": "abc",
                    }
                ]
            }
            with self.assertRaises(SystemExit):
                helper.retain_json(p, moved_dir, check=True)
            # JSON type changes (e.g. false vs 0) must be treated as drift.
            p2 = Path(td) / "types.json"
            p2.write_text('{"physical_gpu_access": false}\n')
            helper.retain_json(p2, {"physical_gpu_access": False}, check=True)
            with self.assertRaises(SystemExit):
                helper.retain_json(p2, {"physical_gpu_access": 0}, check=True)

    def test_stdlib_relocator_works_live_against_580_rm_object(self):
        helper = _load("_lsf_oracle_elf_live", "tools/_lsf_oracle_elf.py")
        rm_obj = helper.discover_rm_object()
        if not rm_obj.is_file():
            self.skipTest("nv-kernel.o_binary not installed")
        loaded = helper.load_relocated_rm_object(rm_obj)
        self.assertEqual(loaded["digest"], helper.DIGEST)
        for sym in (
            "_nv005835rm",
            "_nv005875rm",
            "_nv005777rm",
            "_nv027605rm",
            "_nv005879rm",
            "_nv005781rm",
            "_nv029864rm",
            "_nv028829rm",
            "_nv028812rm",
            "_nv043182rm",
            "_nv043236rm",
            "_nv006000rm",
        ):
            self.assertIn(sym, loaded["defined"], f"Missing required symbol {sym}")


if __name__ == "__main__":
    unittest.main()
