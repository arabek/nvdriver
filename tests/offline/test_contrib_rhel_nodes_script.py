import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "contrib/rhel-5.14-boot/nodes.sh"


class TestContribRhelNodesScript(unittest.TestCase):
    def test_bash_syntax_is_valid(self):
        proc = subprocess.run(
            ["bash", "-n", str(SCRIPT)],
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_takeover_unloads_uvm_and_peermem_before_nvidia(self):
        text = SCRIPT.read_text()
        self.assertIn(
            "for m in nvidia_drm nvidia_modeset nvidia_uvm nvidia_peermem nvidia; do",
            text,
        )

    def test_gpu_node_enumeration_uses_version_sort_for_10_plus_gpus(self):
        text = SCRIPT.read_text()
        self.assertIn("sort -V", text)
        # Verify the exact bash pipeline orders gpu0..gpu12 numerically.
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            for idx in range(13):
                (d / f"nvidia-rs-rmapi-gpu{idx}").write_text("")
            out = subprocess.check_output(
                [
                    "bash",
                    "-c",
                    f'while IFS= read -r n; do [ -e "$n" ] || continue; basename "$n"; done '
                    f'< <(printf "%s\\n" "{d}"/nvidia-rs-rmapi-gpu* | sort -V)',
                ],
                text=True,
            ).splitlines()
            self.assertEqual(out, [f"nvidia-rs-rmapi-gpu{idx}" for idx in range(13)])

    def test_atomic_initstate_update_and_modprobe_mask_guard(self):
        text = SCRIPT.read_text()
        self.assertIn('mv -f "$tmp" "$stage/$m/initstate"', text)
        self.assertIn(
            "if [ -e /usr/bin/nvidia-modprobe ] && [ -e /etc/nvdriver/nvidia-modprobe.mask ]; then",
            text,
        )
        # Verify target counting is guarded against pathname expansion.
        self.assertIn("want=0\nset -f\nfor bdf in $targets; do want=$((want+1)); done\nset +f", text)


if __name__ == "__main__":
    unittest.main()
