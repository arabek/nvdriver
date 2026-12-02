#!/usr/bin/env python3
"""Boot a disposable QEMU/KVM guest running the host Linux kernel, load standalone
nvidia_rs.ko + nvidia_rs_modeset.ko + nvidia_rs_drm.ko (zero stock modules),
execute tools/desktop_drm_smoke.c against /dev/dri/card0 and /dev/nvidia-rs-modeset,
and verify clean module unload with zero kernel oops/warnings.
"""
from pathlib import Path
import json
import os
import pwd
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "target" / "vm-desktop"


def decompress_ko(src: Path, dst: Path) -> None:
    if src.suffix == ".zst":
        subprocess.run(["zstd", "-dc", str(src)], stdout=dst.open("wb"), check=True)
    elif src.suffix == ".xz":
        subprocess.run(["xz", "-dc", str(src)], stdout=dst.open("wb"), check=True)
    elif src.suffix == ".gz":
        subprocess.run(["gzip", "-dc", str(src)], stdout=dst.open("wb"), check=True)
    else:
        shutil.copy2(src, dst)


def find_kernel_mod(name: str) -> Path | None:
    p = subprocess.run(["modinfo", "-n", name], capture_output=True, text=True)
    if p.returncode != 0:
        return None
    path = Path(p.stdout.strip())
    return path if path.exists() else None


def main() -> int:
    OUT.mkdir(parents=True, exist_ok=True)
    smoke_src = ROOT / "tools" / "desktop_drm_smoke.c"
    smoke_bin = OUT / "desktop-drm-smoke"
    if not smoke_src.exists():
        print(f"ERROR: missing {smoke_src}", file=sys.stderr)
        return 2

    subprocess.run(
        ["gcc", "-static", "-O2", "-Wall", "-Wextra", "-o", str(smoke_bin), str(smoke_src)],
        check=True,
    )

    krel = os.uname().release
    vmlinuz = OUT / "vmlinuz"
    if os.environ.get("NV_RS_VMLINUZ"):
        shutil.copy2(os.environ["NV_RS_VMLINUZ"], vmlinuz)
    elif Path(f"/usr/lib/modules/{krel}/vmlinuz").is_file():
        shutil.copy2(f"/usr/lib/modules/{krel}/vmlinuz", vmlinuz)
    else:
        subprocess.run(
            ["sudo", "-n", "cat", f"/boot/vmlinuz-{krel}"],
            stdout=vmlinuz.open("wb"),
            check=True,
        )

    for ko in ("nvidia_rs.ko", "nvidia_rs_modeset.ko", "nvidia_rs_drm.ko"):
        if not (ROOT / "kernel-open" / ko).exists():
            print(f"ERROR: missing kernel-open/{ko}; run 'make modules' first", file=sys.stderr)
            return 2

    with tempfile.TemporaryDirectory(prefix="nvrs-desktop-initramfs-") as tmp:
        fs = Path(tmp)
        for d in ("bin", "dev", "proc", "sys", "tmp", "mods"):
            (fs / d).mkdir(parents=True, exist_ok=True)
        shutil.copy2(os.environ.get("BUSYBOX", "/usr/bin/busybox"), fs / "bin" / "busybox")
        shutil.copy2(smoke_bin, fs / "desktop-drm-smoke")

        load_deps: list[str] = []
        for dep in ("ttm", "drm_ttm_helper"):
            dep_path = find_kernel_mod(dep)
            if dep_path:
                decompress_ko(dep_path, fs / "mods" / f"{dep}.ko")
                load_deps.append(f"/mods/{dep}.ko")

        for ko in ("nvidia_rs.ko", "nvidia_rs_modeset.ko", "nvidia_rs_drm.ko"):
            shutil.copy2(ROOT / "kernel-open" / ko, fs / "mods" / ko)

        dep_lines = "\n".join(f"insmod {d} || echo NV_RS_DEP_FAIL {d}" for d in load_deps)
        init_script = f"""#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
echo NV_RS_DESKTOP_VM_START
{dep_lines}
insmod /mods/nvidia_rs.ko pci_target="" || {{ echo NV_RS_MOD_FAIL nvidia_rs; poweroff -f; }}
insmod /mods/nvidia_rs_modeset.ko virtual_display=1 || {{ echo NV_RS_MOD_FAIL nvidia_rs_modeset; poweroff -f; }}
insmod /mods/nvidia_rs_drm.ko modeset=1 compat_drm_name=1 || {{ echo NV_RS_MOD_FAIL nvidia_rs_drm; poweroff -f; }}
echo NV_RS_DESKTOP_MODULES_LOADED
ls -la /dev/dri /dev/nvidia-rs-modeset 2>&1 || true
if /desktop-drm-smoke /dev/dri/card0 /dev/nvidia-rs-modeset > /tmp/smoke.json; then
    echo "NV_RS_DESKTOP_JSON $(cat /tmp/smoke.json)"
    echo NV_RS_DESKTOP_SMOKE_OK
else
    echo "NV_RS_DESKTOP_JSON $(cat /tmp/smoke.json)"
    echo NV_RS_DESKTOP_SMOKE_FAIL exit=$?
fi
if rmmod nvidia_rs_drm && rmmod nvidia_rs_modeset && rmmod nvidia_rs; then
    echo NV_RS_DESKTOP_CLEAN_UNLOAD
else
    echo NV_RS_DESKTOP_UNLOAD_FAIL
fi
sync
poweroff -f
"""
        init_path = fs / "init"
        init_path.write_text(init_script)
        init_path.chmod(0o755)

        initrd = OUT / "initramfs.cpio.gz"
        find_p = subprocess.Popen(["find", ".", "-print0"], cwd=fs, stdout=subprocess.PIPE)
        cpio_p = subprocess.Popen(
            ["cpio", "--null", "-o", "-H", "newc"],
            cwd=fs,
            stdin=find_p.stdout,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
        )
        assert find_p.stdout is not None
        find_p.stdout.close()
        with initrd.open("wb") as out_f:
            gzip_p = subprocess.Popen(["gzip", "-n", "-1"], stdin=cpio_p.stdout, stdout=out_f)
            assert cpio_p.stdout is not None
            cpio_p.stdout.close()
            assert gzip_p.wait() == 0
        assert cpio_p.wait() == 0
        assert find_p.wait() == 0

    user = pwd.getpwuid(os.getuid()).pw_name
    qemu = (
        ["qemu-system-x86_64"]
        if os.access("/dev/kvm", os.R_OK | os.W_OK)
        else ["sudo", "-n", "-u", user, "-g", "kvm", "qemu-system-x86_64"]
    )
    args = qemu + [
        "-machine", "q35,accel=kvm",
        "-cpu", "host",
        "-m", "1024",
        "-smp", "2",
        "-nodefaults",
        "-display", "none",
        "-serial", "stdio",
        "-monitor", "none",
        "-no-reboot",
        "-nic", "none",
        "-kernel", str(vmlinuz),
        "-initrd", str(OUT / "initramfs.cpio.gz"),
        "-append", "console=ttyS0 rdinit=/init panic=-1 nokaslr ignore_loglevel",
    ]

    p = subprocess.run(args, capture_output=True, text=True, timeout=90)
    out = p.stdout + p.stderr
    (ROOT / "reports" / "vm-desktop-drm-serial.log").write_text(out)

    errors: list[str] = []
    for marker in (
        "NV_RS_DESKTOP_VM_START",
        "NV_RS_DESKTOP_MODULES_LOADED",
        "NV_RS_DESKTOP_SMOKE_OK",
        "NV_RS_DESKTOP_CLEAN_UNLOAD",
    ):
        if marker not in out:
            errors.append(f"missing marker: {marker}")
    for bad in ("BUG:", "Oops:", "WARNING: CPU:", "checksum is invalid", "NV_RS_MOD_FAIL", "NV_RS_DESKTOP_SMOKE_FAIL", "NV_RS_DESKTOP_UNLOAD_FAIL"):
        if bad in out:
            errors.append(f"found error pattern: {bad}")

    smoke_json = None
    for line in out.splitlines():
        line = line.strip()
        if line.startswith("NV_RS_DESKTOP_JSON "):
            try:
                smoke_json = json.loads(line[len("NV_RS_DESKTOP_JSON "):])
            except json.JSONDecodeError:
                pass

    report = {
        "passed": len(errors) == 0 and p.returncode == 0 and bool(smoke_json and smoke_json.get("passed")),
        "errors": errors,
        "exit_code": p.returncode,
        "smoke_result": smoke_json,
    }
    print(json.dumps(report, indent=2))
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
