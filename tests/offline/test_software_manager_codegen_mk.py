import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MK = ROOT / "tests/software-manager/codegen.mk"


class TestSoftwareManagerCodegenMk(unittest.TestCase):
    def test_missing_rustc_fails_loudly_instead_of_false_green(self):
        with tempfile.TemporaryDirectory() as empty_home:
            env = {
                "PATH": "/usr/local/bin:/usr/bin:/bin",
                "HOME": empty_home,
                "CARGO_HOME": str(Path(empty_home) / "no-cargo"),
            }
            proc = subprocess.run(
                ["make", "-f", str(MK)],
                cwd=empty_home,
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("rustc not found", proc.stderr)

    def test_uses_toolchain_vars_and_quotes_rustc(self):
        text = MK.read_text()
        self.assertIn('"$(RUSTC)"', text)
        self.assertIn("$(LD) -r", text)
        self.assertIn("$(OBJCOPY) --remove-section", text)
        self.assertIn("rm -f $(TASK_OUT)/libnv_rs_abi.rlib", text)


if __name__ == "__main__":
    unittest.main()
