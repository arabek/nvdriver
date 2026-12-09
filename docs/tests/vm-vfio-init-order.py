#!/usr/bin/env python3
"""Offline check that the guest insmod'es the stock driver after the 9p mounts.

The stock driver reads its GSP firmware through the direct firmware loader, whose search paths are
/lib/firmware/updates/<UTS_RELEASE>, /lib/firmware/updates, /lib/firmware/<UTS_RELEASE> and
/lib/firmware (drivers/base/firmware_loader/main.c, fw_path[]). In the guest root /lib is a symlink to
usr/lib, so /lib/firmware only exists once the hostusr 9p share is mounted at /usr. A driver module
insmod'ed before the mounts fails with "Direct firmware load for nvidia/.../gsp_ga10x.bin failed with
error -2", and the load block's second insmod then reports "File exists".

The builder's host reads are stubbed so this runs without a kernel build tree, busybox or QEMU.

Run: python3 docs/tests/vm-vfio-init-order.py
"""
from __future__ import annotations

import shutil
import sys
import tempfile
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/vm"))

import run_vfio_guest as vfio  # noqa: E402

STOCK_DRIVER_NAMES = ("nvidia.ko", "nvidia-uvm.ko")
STUB_KMODS = ("kernel/drivers/virtio/virtio_ring.ko", "kernel/drivers/virtio/virtio.ko",
              "kernel/drivers/virtio/virtio_pci_modern_dev.ko", "kernel/drivers/virtio/virtio_pci.ko",
              "kernel/fs/netfs/netfs.ko", "kernel/net/9p/9pnet.ko", "kernel/net/9p/9pnet_virtio.ko",
              "kernel/fs/9p/9p.ko", "kernel/crypto/ecc.ko", "video/nvidia.ko", "video/nvidia-uvm.ko")


def build_init(driver: str) -> dict:
    """Run the real builder against a stubbed kernel module tree and read back what it generated."""
    with tempfile.TemporaryDirectory() as td:
        out = Path(td) / "out"
        kbase = Path(td) / "kbase"
        for rel in STUB_KMODS:
            (kbase / rel).parent.mkdir(parents=True, exist_ok=True)
            (kbase / rel).write_bytes(b"\x7fELF-mock-kmod")
        out.mkdir(parents=True, exist_ok=True)
        vmlinuz = out / "vmlinuz"
        vmlinuz.write_bytes(b"MZ-mock")

        def fake_kind(_kbase: Path, rel: str, _builtin: set[str]) -> tuple[str, Path | None]:
            src = kbase / rel
            return ("module", src) if src.exists() else ("missing", None)

        def fake_stage(_kind: str, src: Path, dst: Path) -> Path:
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(src.read_bytes())
            return dst

        with (
            mock.patch.object(vfio, "VMLINUZ", vmlinuz),
            mock.patch.object(vfio, "stage_busybox", lambda fs: None),
            mock.patch.object(vfio, "resolve_host_kmod_kind", fake_kind),
            mock.patch.object(vfio, "stage_host_kmod", fake_stage),
            mock.patch.object(vfio, "resolve_kernel_image", lambda kbase: vmlinuz),
            mock.patch.object(vfio, "sh", lambda cmd: 0),
            mock.patch.object(shutil, "copy2", lambda src, dst: dst),
        ):
            vfio.build_initramfs("echo run", "", driver, out, out / "initramfs.cpio.gz")

        root = out / "root"
        link = root / "lib"
        return {
            "init": (root / "init").read_text(),
            "staged": sorted(p.name for p in (root / "kmods").glob("*.ko")),
            "lib_target": str(link.resolve()) if link.is_symlink() else "not a symlink",
        }


def main() -> int:
    failures: list[str] = []

    stock = build_init("stock")
    lines = stock["init"].splitlines()
    mount_line = next((i for i, line in enumerate(lines) if "mount -t 9p" in line and "hostusr /usr" in line), None)
    if mount_line is None:
        failures.append("no hostusr 9p mount line in /init")
    else:
        pre = [line for line in lines[:mount_line] if line.startswith("insmod ")]
        hit = [line for line in pre if any(n in line for n in STOCK_DRIVER_NAMES)]
        if hit:
            failures.append(f"driver module insmod'ed before the 9p mount: {hit[0]!r}")
        post = lines[mount_line:]
        if not any("insmod" in line and "nvidia.ko" in line for line in post):
            failures.append("load block does not insmod nvidia.ko after the mount")
    if not stock["lib_target"].endswith("usr/lib"):
        failures.append(f"/lib does not resolve to usr/lib, so /lib/firmware cannot reach the mount: {stock['lib_target']}")
    for name in STOCK_DRIVER_NAMES + ("virtio_ring.ko", "virtio.ko", "virtio_pci_modern_dev.ko", "virtio_pci.ko",
                                 "9p.ko", "9pnet.ko", "9pnet_virtio.ko", "netfs.ko"):
        if name not in stock["staged"]:
            failures.append(f"{name} is not staged in /kmods")

    rust = build_init("rust")
    rust_lines = rust["init"].splitlines()
    if not any("nvidia_rs.ko" in line for line in rust_lines):
        failures.append("rust arm /init does not insmod nvidia_rs.ko")
    if any("insmod /kmods/nvidia" in line for line in rust_lines):
        failures.append("rust arm insmod'es a stock driver module")

    print("== stock arm, insmod lines before the hostusr mount")
    for line in lines[: (mount_line if mount_line is not None else 0)]:
        if line.startswith("insmod "):
            print(f"   {line}")
    print("== stock arm, first driver insmod after the mount")
    for line in lines[(mount_line or 0):]:
        if "insmod" in line and "nvidia.ko" in line:
            print(f"   {line}")
            break
    print(f"staged kmods: {' '.join(stock['staged'])}")
    print(f"/lib -> {stock['lib_target']}")

    if failures:
        for f in failures:
            print(f"FAIL: {f}")
        return 1
    print("ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
