#!/usr/bin/env python3
"""Disposable VFIO QEMU/KVM VM runner for testing nvidia_rs.ko on real physical GPUs.

Passes one or more IOMMU-isolated NVIDIA GPUs (default 0000:b3:00.0) into a lightweight
QEMU/KVM VM running the host kernel + 9p mounts of /usr and the repo, loads
kernel-open/nvidia_rs.ko inside the VM, runs a test command (default: cuda-parity-suite),
and powers off the VM.

If nvidia_rs.ko oopses, deadlocks, or panics inside the VM, only the disposable VM exits (~3s);
the host kernel stays 100% untainted and never needs a reboot.

Run `--self-check` for the offline unit test suite (touches no GPU or sysfs).
"""
from __future__ import annotations

import argparse
import gzip
import json
import lzma
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Sequence, Tuple

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "target/vm-vfio"
FS = OUT / "root"
VMLINUZ = ROOT / "target/vm/vmlinuz"
INITRAMFS = OUT / "initramfs.cpio.gz"
LOG_OUT = ROOT / "reports/vfio-guest-serial.log"
REPORT_OUT = ROOT / "reports/vfio-guest-result.json"

KMODS_ORDER = [
    ("netfs", "kernel/fs/netfs/netfs.ko"),
    ("fscache", "kernel/fs/fscache/fscache.ko"),
    ("9pnet", "kernel/net/9p/9pnet.ko"),
    ("9pnet_virtio", "kernel/net/9p/9pnet_virtio.ko"),
    ("9p", "kernel/fs/9p/9p.ko"),
]


def sh(cmd: str, check: bool = True, timeout: int = 60) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, shell=True, text=True, capture_output=True, check=check, timeout=timeout)


def pci_slot_prefix(bdf: str) -> str:
    """Returns `domain:bus:slot` (dropping `.func`), e.g. `0000:01:00.0` -> `0000:01:00`."""
    return bdf.rsplit(".", 1)[0]


def validate_iommu_group(bdf: str, members: Sequence[str]) -> List[str]:
    """Validates an IOMMU group for VFIO passthrough.

    Accepts either a single-device group (`[bdf]`) or a consumer multifunction GPU
    group where every member shares the exact same `domain:bus:slot` prefix (e.g.,
    `.0` GPU + `.1` HDA audio + `.2` USB-C + `.3` UCSI). Rejects any group containing
    unrelated PCI devices.
    """
    ordered = sorted(set(members))
    if bdf not in ordered:
        raise RuntimeError(f"{bdf} not present in IOMMU group members: {ordered}")
    slot = pci_slot_prefix(bdf)
    foreign = [m for m in ordered if pci_slot_prefix(m) != slot]
    if foreign:
        raise RuntimeError(f"{bdf} IOMMU group is not isolated (unrelated devices: {foreign}, all: {ordered})")
    return ordered


def find_nvidia_dev_holders(proc_root: Path = Path("/proc")) -> List[Tuple[int, str, str]]:
    """Returns `[(pid, comm, target_path), ...]` for processes holding `/dev/nvidia*` open.

    Scans both `/proc/<pid>/fd` and live worker threads under `/proc/<pid>/task/<tid>/fd`
    so an exited thread-group leader (e.g. `pthread_exit()`) or unshared worker FD table
    cannot hide an active `/dev/nvidia*` holder. Fails closed (raises `RuntimeError`) if
    `/proc`, `task/`, or any readable thread's `fd/` directory cannot be inspected (e.g.
    `PermissionError` when running unprivileged), while tolerating transient
    `FileNotFoundError` / `ProcessLookupError` from fully departed processes or threads.
    """
    holders: List[Tuple[int, str, str]] = []
    if not proc_root.is_dir():
        raise RuntimeError(
            f"Cannot scan {proc_root} for active /dev/nvidia* holders (not a directory)"
        )
    for entry in proc_root.iterdir():
        if not entry.name.isdigit():
            continue
        pid = int(entry.name)
        fd_dirs: List[Path] = [entry / "fd"]
        task_dir = entry / "task"
        try:
            task_entries = list(task_dir.iterdir())
        except (FileNotFoundError, ProcessLookupError):
            task_entries = []
        except OSError as exc:
            raise RuntimeError(
                f"Incomplete /dev/nvidia* holder scan: cannot inspect {task_dir} ({exc}). "
                "Re-run with sufficient privileges (e.g. sudo) or pass --force-unbind at your own risk."
            ) from exc
        for tid_entry in task_entries:
            if tid_entry.name.isdigit() and tid_entry.name != entry.name:
                fd_dirs.append(tid_entry / "fd")

        comm = ""
        found = False
        for fd_dir in fd_dirs:
            try:
                fds = list(fd_dir.iterdir())
            except (FileNotFoundError, ProcessLookupError):
                continue
            except OSError as exc:
                raise RuntimeError(
                    f"Incomplete /dev/nvidia* holder scan: cannot inspect {fd_dir} ({exc}). "
                    "Re-run with sufficient privileges (e.g. sudo) or pass --force-unbind at your own risk."
                ) from exc
            for fd in fds:
                try:
                    target = os.readlink(fd)
                except (FileNotFoundError, ProcessLookupError):
                    continue
                except OSError as exc:
                    raise RuntimeError(
                        f"Incomplete /dev/nvidia* holder scan: cannot readlink {fd} ({exc}). "
                        "Re-run with sufficient privileges (e.g. sudo) or pass --force-unbind at your own risk."
                    ) from exc
                if target.startswith("/dev/nvidia"):
                    if not comm:
                        try:
                            comm = (entry / "comm").read_text().strip()
                        except OSError:
                            comm = "?"
                    holders.append((pid, comm, target))
                    found = True
                    break
            if found:
                break
    return holders


def ensure_vfio_bound(bdf: str, *, force_unbind: bool = False) -> None:
    iommu_dir = Path(f"/sys/bus/pci/devices/{bdf}/iommu_group/devices")
    if not iommu_dir.exists():
        raise RuntimeError(f"{bdf} has no IOMMU group (is intel_iommu=on / amd_iommu=on active?)")
    members = validate_iommu_group(bdf, [p.name for p in iommu_dir.iterdir()])

    # Check whether any member is still bound to stock `nvidia` while processes hold `/dev/nvidia*`.
    needs_nvidia_unbind = False
    for dev in members:
        drv_link = Path(f"/sys/bus/pci/devices/{dev}/driver")
        if drv_link.exists() and drv_link.resolve().name == "nvidia":
            needs_nvidia_unbind = True
            break
    if needs_nvidia_unbind and not force_unbind:
        holders = find_nvidia_dev_holders()
        if holders:
            summary = ", ".join(f"pid={p}({c}:{t})" for p, c, t in holders[:8])
            raise RuntimeError(
                f"Refusing to unbind {bdf} from stock nvidia while processes hold /dev/nvidia* "
                f"({summary}). Stop GPU services first (or pass --force-unbind at your own risk)."
            )

    # Bind every member of the same-slot IOMMU group to vfio-pci so VFIO group ownership succeeds.
    for dev in members:
        drv_link = Path(f"/sys/bus/pci/devices/{dev}/driver")
        if drv_link.exists():
            drv = drv_link.resolve().name
            if drv == "vfio-pci":
                continue
            sh(f"echo {dev} | sudo tee /sys/bus/pci/drivers/{drv}/unbind >/dev/null")

        sh(f"echo vfio-pci | sudo tee /sys/bus/pci/devices/{dev}/driver_override >/dev/null")
        sh(f"echo {dev} | sudo tee /sys/bus/pci/drivers/vfio-pci/bind >/dev/null")


def resolve_host_kmod(kbase: Path, rel_ko: str, builtin_lines: Optional[set[str]] = None) -> Tuple[str, Optional[Path]]:
    """Resolves a host kernel module path across `.ko`, `.ko.zst`, `.ko.xz`, `.ko.gz`, or built-in.

    Returns `(kind, path)` where `kind` is one of `"builtin"`, `"raw"`, `"zst"`, `"xz"`, `"gz"`, or `"missing"`.
    """
    if builtin_lines is not None and rel_ko in builtin_lines:
        return "builtin", None
    raw = kbase / rel_ko
    if raw.exists():
        return "raw", raw
    for kind, suffix in (("zst", ".zst"), ("xz", ".xz"), ("gz", ".gz")):
        cand = kbase / (rel_ko + suffix)
        if cand.exists():
            return kind, cand
    return "missing", None


def stage_host_kmod(kind: str, src: Path, dst_ko: Path) -> None:
    """Stages a raw or compressed kernel module as an uncompressed `.ko` inside the initramfs."""
    if kind == "raw":
        shutil.copy2(src, dst_ko)
    elif kind == "gz":
        with gzip.open(src, "rb") as fin, dst_ko.open("wb") as fout:
            shutil.copyfileobj(fin, fout)
    elif kind == "xz":
        with lzma.open(src, "rb") as fin, dst_ko.open("wb") as fout:
            shutil.copyfileobj(fin, fout)
    elif kind == "zst":
        zstd_bin = shutil.which("zstd") or shutil.which("unzstd")
        if not zstd_bin:
            raise RuntimeError(f"zstd is required to decompress {src}")
        subprocess.run([zstd_bin, "-d", "-q", "-f", str(src), "-o", str(dst_ko)], check=True)
    else:
        raise ValueError(f"unsupported kmod kind: {kind}")


def build_vfio_device_arg(bdf: str, bus: str, *, rombar_off: bool = False, romfile: Optional[str] = None) -> str:
    """Constructs the QEMU `-device vfio-pci,...` argument."""
    parts = ["vfio-pci", f"host={bdf}", f"bus={bus}"]
    if rombar_off:
        parts.append("rombar=0")
    if romfile:
        parts.append(f"romfile={romfile.replace(',', ',,')}")
    return ",".join(parts)


def evaluate_clean_unload(driver: str, serial_log: str) -> bool:
    """Checks whether the guest driver unloaded cleanly across GV100, Maxwell/Pascal, and GSP-RM."""
    if any(tok in serial_log for tok in ("BUG:", "Oops:", "Kernel panic")):
        return False
    if driver != "rust":
        return True
    # Only enforce GV100 GR teardown sentinel `4752001a 00000000` when GV100 GR bring-up ran.
    if "bringup note 475200" in serial_log:
        return "4752001a 00000000" in serial_log
    return "NV_RS_VFIO_RMMOD_OK" in serial_log


def build_initramfs(guest_cmd: str, extra_modparams: str, driver: str, out_dir: Path, initramfs_path: Path) -> None:
    fs = out_dir / "root"
    if fs.exists():
        shutil.rmtree(fs)
    for d in ("bin", "dev", "etc", "proc", "sys", "tmp", "usr", "repo", "run", "kmods"):
        (fs / d).mkdir(parents=True, exist_ok=True)
    for link_name, target in (("lib", "usr/lib"), ("lib64", "usr/lib64"), ("sbin", "usr/sbin")):
        (fs / link_name).symlink_to(target)

    shutil.copy2("/usr/bin/busybox", fs / "bin/busybox")
    shutil.copy2("/etc/ld.so.cache", fs / "etc/ld.so.cache")

    kver = os.uname().release
    kbase = Path(f"/lib/modules/{kver}")
    builtin_file = kbase / "modules.builtin"
    builtin_lines = set(builtin_file.read_text().splitlines()) if builtin_file.exists() else set()
    staged_kmods: List[str] = []
    for _, rel in KMODS_ORDER:
        kind, src = resolve_host_kmod(kbase, rel, builtin_lines)
        if kind == "builtin":
            continue
        if kind == "missing" or src is None:
            raise FileNotFoundError(f"Missing host kernel module: {kbase / rel} (also checked .zst/.xz/.gz/builtin)")
        ko_name = Path(rel).name
        stage_host_kmod(kind, src, fs / "kmods" / ko_name)
        staged_kmods.append(ko_name)

    if not VMLINUZ.exists():
        VMLINUZ.parent.mkdir(parents=True, exist_ok=True)
        sh(f"sudo -n cat /boot/vmlinuz-{kver} > {VMLINUZ}")

    kmod_insmod_lines = "\n".join(f"insmod /kmods/{name}" for name in staged_kmods)

    if driver == "stock":
        load_block = f"""
STOCK_DIR="/usr/lib/modules/{kver}/updates/dkms"
[ -f "$STOCK_DIR/nvidia.ko" ] || STOCK_DIR="/repo/target/stock-580-kmods"
insmod /usr/lib/modules/{kver}/kernel/drivers/gpu/drm/drm.ko && \\
insmod "$STOCK_DIR/nvidia.ko" {extra_modparams} && \\
insmod "$STOCK_DIR/nvidia-uvm.ko" && \\
echo "NV_RS_VFIO_INSMOD_OK $GPU_BDFS stock" || {{ echo "NV_RS_VFIO_INSMOD_FAIL $GPU_BDFS stock"; dmesg | tail -n 40; poweroff -f; }}
mknod -m 666 /dev/nvidiactl c 195 255 2>/dev/null || true
i=0
while [ "$i" -lt "$GPU_COUNT" ]; do
    mknod -m 666 "/dev/nvidia$i" c 195 "$i" 2>/dev/null || true
    i=$((i + 1))
done
UVM_MAJ=$(awk '$2=="nvidia-uvm"{{print $1}}' /proc/devices)
[ -n "$UVM_MAJ" ] && mknod -m 666 /dev/nvidia-uvm c "$UVM_MAJ" 0 2>/dev/null || true
"""
        unload_block = """
rmmod nvidia_uvm 2>/dev/null || true
if rmmod nvidia; then echo "NV_RS_VFIO_RMMOD_OK"; else echo "NV_RS_VFIO_RMMOD_FAIL"; fi
"""
    else:
        load_block = f"""
if insmod /repo/kernel-open/nvidia_rs.ko pci_target="$GPU_BDFS" runtime_engines=1 {extra_modparams}; then
    echo "NV_RS_VFIO_INSMOD_OK $GPU_BDFS"
else
    echo "NV_RS_VFIO_INSMOD_FAIL $GPU_BDFS"
    dmesg | tail -n 40
    poweroff -f
fi

# Expose standalone /dev/nvidia* character device nodes + /proc/driver/nvidia/params + /sys/module/nvidia*/initstate
touch /dev/nvidiactl /dev/nvidia-uvm
mount --bind /dev/nvidia-rs-rmapi-ctl /dev/nvidiactl
mount --bind /dev/nvidia-rs-uvm /dev/nvidia-uvm
ln -sf ../nvidiactl /dev/char/195:255
i=0
while [ "$i" -lt "$GPU_COUNT" ]; do
    if [ -e "/dev/nvidia-rs-rmapi-gpu$i" ]; then
        touch "/dev/nvidia$i"
        mount --bind "/dev/nvidia-rs-rmapi-gpu$i" "/dev/nvidia$i"
        ln -sf "../nvidia$i" "/dev/char/195:$i"
    fi
    i=$((i + 1))
done

mkdir -p /tmp/proc_driver/nvidia/gpus
for bdf in $GPU_BDF_LIST; do
    mkdir -p "/tmp/proc_driver/nvidia/gpus/$bdf"
done
printf 'ModifyDeviceFiles: 0\\nDeviceFileUID: 0\\nDeviceFileGID: 0\\nDeviceFileMode: 438\\n' > /tmp/proc_driver/nvidia/params
mount --bind /tmp/proc_driver /proc/driver

mkdir -p /tmp/sys_module/nvidia /tmp/sys_module/nvidia_uvm
echo live > /tmp/sys_module/nvidia/initstate
echo live > /tmp/sys_module/nvidia_uvm/initstate
mount --bind /tmp/sys_module /sys/module
"""
        unload_block = """
for bdf in $GPU_BDF_LIST; do
    echo "$bdf" > /sys/bus/pci/drivers/nvidia_rs/unbind 2>/dev/null || true
done
if rmmod nvidia_rs; then
    echo "NV_RS_VFIO_RMMOD_OK"
else
    echo "NV_RS_VFIO_RMMOD_FAIL"
fi
"""

    init_script = f"""#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mkdir -p /dev/pts /dev/shm /dev/char /tmp
mount -t devpts devpts /dev/pts
mount -t tmpfs -o mode=1777 tmpfs /dev/shm
mount -t tmpfs tmpfs /tmp

echo "NV_RS_VFIO_BOOT_OK"
{kmod_insmod_lines}

mount -t 9p -o trans=virtio,version=9p2000.L,ro,msize=1048576 hostusr /usr
mount -t 9p -o trans=virtio,version=9p2000.L,msize=1048576 repo /repo
export PATH="/bin:/usr/bin:/usr/sbin"
export LD_LIBRARY_PATH="/usr/lib/x86_64-linux-gnu:/usr/local/cuda/lib64"

echo "NV_RS_VFIO_PCI_DEVICES:"
ls -la /sys/bus/pci/devices/
GPU_BDF=""
GPU_BDFS=""
GPU_BDF_LIST=""
GPU_COUNT=0
for p in /sys/bus/pci/devices/*; do
    v=$(cat "$p/vendor" 2>/dev/null || true)
    d=$(cat "$p/device" 2>/dev/null || true)
    c=$(cat "$p/class" 2>/dev/null || true)
    case "$c" in
        0x03*) ;;
        *) continue ;;
    esac
    if [ "$v" = "0x10de" ]; then
        bdf=$(basename "$p")
        if [ -z "$GPU_BDF" ]; then
            GPU_BDF="$bdf"
            GPU_BDFS="$bdf"
        else
            GPU_BDFS="$GPU_BDFS,$bdf"
        fi
        GPU_BDF_LIST="$GPU_BDF_LIST $bdf"
        GPU_COUNT=$((GPU_COUNT + 1))
        echo "NV_RS_VFIO_FOUND_GPU $bdf vendor=$v device=$d class=$c index=$((GPU_COUNT - 1))"
    fi
done

if [ "$GPU_COUNT" -eq 0 ]; then
    echo "NV_RS_VFIO_ERROR no_nvidia_gpu_found"
    poweroff -f
fi
{load_block}
echo "NV_RS_VFIO_RUN_START"
{guest_cmd}
RC=$?
echo "NV_RS_VFIO_RUN_END rc=$RC"
{unload_block}
dmesg | grep -E 'nvidia_rs|NVRM|4752001a|BUG|Oops' | tail -n 80
sync
poweroff -f
"""
    init_path = fs / "init"
    init_path.write_text(init_script)
    init_path.chmod(0o755)
    sh(f"(cd {fs} && find . -print0 | cpio --null -o -H newc 2>/dev/null | gzip -n -1 > {initramfs_path})")


def run_self_check() -> int:
    """Offline unit test suite verifying VFIO runner helpers without touching any GPU."""
    # 1. IOMMU group validation: single-device V100 and consumer multifunction GPU pass; unrelated fails.
    assert validate_iommu_group("0000:b3:00.0", ["0000:b3:00.0"]) == ["0000:b3:00.0"]
    assert validate_iommu_group(
        "0000:01:00.0",
        ["0000:01:00.1", "0000:01:00.0", "0000:01:00.2", "0000:01:00.3"],
    ) == ["0000:01:00.0", "0000:01:00.1", "0000:01:00.2", "0000:01:00.3"]
    try:
        validate_iommu_group("0000:01:00.0", ["0000:01:00.0", "0000:02:00.0"])
        raise AssertionError("expected unrelated PCI device in IOMMU group to fail")
    except RuntimeError:
        pass

    # 2. QEMU vfio-pci device argument generation with --rombar-off and --romfile.
    assert build_vfio_device_arg("0000:01:00.0", "rp0") == "vfio-pci,host=0000:01:00.0,bus=rp0"
    assert (
        build_vfio_device_arg("0000:01:00.0", "rp0", rombar_off=True)
        == "vfio-pci,host=0000:01:00.0,bus=rp0,rombar=0"
    )
    assert (
        build_vfio_device_arg("0000:01:00.0", "sw_dn0", rombar_off=True, romfile="/tmp/vbios.rom")
        == "vfio-pci,host=0000:01:00.0,bus=sw_dn0,rombar=0,romfile=/tmp/vbios.rom"
    )
    assert (
        build_vfio_device_arg("0000:01:00.0", "rp0", romfile="/tmp/gpu,backup.rom")
        == "vfio-pci,host=0000:01:00.0,bus=rp0,romfile=/tmp/gpu,,backup.rom"
    )

    # 3. Clean unload verification across GV100, GSP-RM/Pascal, and Oops detection.
    assert evaluate_clean_unload("rust", "bringup note 47520001\nbringup note 4752001a 00000000\nNV_RS_VFIO_RMMOD_OK")
    assert not evaluate_clean_unload("rust", "bringup note 47520001\nNV_RS_VFIO_RMMOD_OK")
    assert evaluate_clean_unload("rust", "GSP-RM up\nNV_RS_VFIO_RMMOD_OK")
    assert not evaluate_clean_unload("rust", "GSP-RM up\nBUG: unable to handle\nNV_RS_VFIO_RMMOD_OK")

    # 4. Compressed & built-in kmod resolution + staging.
    with tempfile.TemporaryDirectory() as td:
        kbase = Path(td)
        (kbase / "kernel/net/9p").mkdir(parents=True)
        gz_src = kbase / "kernel/net/9p/9pnet.ko.gz"
        with gzip.open(gz_src, "wb") as f:
            f.write(b"\x7fELFfake-kmod")
        kind, src = resolve_host_kmod(kbase, "kernel/net/9p/9pnet.ko", set())
        assert kind == "gz" and src == gz_src
        out_ko = kbase / "9pnet.ko"
        stage_host_kmod(kind, src, out_ko)
        assert out_ko.read_bytes() == b"\x7fELFfake-kmod"
        assert resolve_host_kmod(kbase, "kernel/fs/9p/9p.ko", {"kernel/fs/9p/9p.ko"}) == ("builtin", None)
        assert resolve_host_kmod(kbase, "kernel/fs/missing.ko", set()) == ("missing", None)

    # 5. Active /dev/nvidia* holder scan: detects holders, tolerates vanishing pids, fails closed on errors.
    with tempfile.TemporaryDirectory() as td:
        proc = Path(td)
        # Disappearing process (pid dir without fd/) is tolerated.
        (proc / "100").mkdir()
        # Clean process with non-nvidia fd.
        (proc / "101/fd").mkdir(parents=True)
        os.symlink("/dev/null", proc / "101/fd/0")
        assert find_nvidia_dev_holders(proc) == []

        # Process holding /dev/nvidia0 is detected.
        (proc / "102/fd").mkdir(parents=True)
        (proc / "102/comm").write_text("python3\n")
        os.symlink("/dev/nvidia0", proc / "102/fd/3")
        assert find_nvidia_dev_holders(proc) == [(102, "python3", "/dev/nvidia0")]

        # Exited main thread (empty leader fd/) with live worker thread holding /dev/nvidia0.
        (proc / "104/fd").mkdir(parents=True)
        (proc / "104/comm").write_text("worker\n")
        (proc / "104/task/104/fd").mkdir(parents=True)
        (proc / "104/task/105/fd").mkdir(parents=True)
        os.symlink("/dev/nvidia0", proc / "104/task/105/fd/4")
        assert sorted(find_nvidia_dev_holders(proc)) == [
            (102, "python3", "/dev/nvidia0"),
            (104, "worker", "/dev/nvidia0"),
        ]

        # Non-symlink or unreadable fd/ fails closed instead of silently skipping.
        (proc / "103").mkdir()
        (proc / "103/fd").write_text("not-a-dir")
        try:
            find_nvidia_dev_holders(proc)
            raise AssertionError("expected unreadable fd entry to fail closed")
        except RuntimeError as exc:
            assert "Incomplete /dev/nvidia* holder scan" in str(exc)

        # Unreadable worker thread task/<tid>/fd also fails closed.
        (proc / "103/fd").unlink()
        (proc / "105/fd").mkdir(parents=True)
        (proc / "105/task/106").mkdir(parents=True)
        (proc / "105/task/106/fd").write_text("not-a-dir")
        try:
            find_nvidia_dev_holders(proc)
            raise AssertionError("expected unreadable worker fd entry to fail closed")
        except RuntimeError as exc:
            assert "Incomplete /dev/nvidia* holder scan" in str(exc)

    print(json.dumps({"self_check": "PASS", "checks": 5}, indent=2))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Run nvidia_rs.ko or stock nvidia.ko on one or more VFIO-passed GPUs inside a disposable QEMU/KVM VM")
    ap.add_argument("--self-check", action="store_true", help="Run offline unit tests without touching any GPU")
    ap.add_argument(
        "--bdf",
        action="append",
        default=None,
        help="Host PCI BDF to pass through (may be repeated; default: 0000:b3:00.0)",
    )
    ap.add_argument("--driver", choices=("rust", "stock"), default="rust", help="Driver to load inside the VM")
    ap.add_argument("--timeout", type=int, default=90, help="QEMU wall-clock timeout in seconds")
    ap.add_argument("--modparams", default="", help="Extra kernel module parameters")
    ap.add_argument("--rombar-off", action="store_true", help="Pass rombar=0 to QEMU vfio-pci (recommended on Turing+ consumer cards)")
    ap.add_argument("--romfile", default=None, help="Optional dumped VBIOS ROM file passed via romfile=<path> to QEMU vfio-pci")
    ap.add_argument("--force-unbind", action="store_true", help="Allow unbinding stock nvidia even if /dev/nvidia* holders exist")
    ap.add_argument(
        "--cmd",
        default='/repo/target/hardware-hello/cuda-parity-suite /repo/target/hardware-hello/native_hello.sm70.cubin "$GPU_BDF"',
        help="Command to execute inside the guest VM ($GPU_BDF is the first GPU BDF, $GPU_BDFS is comma-separated)",
    )
    args = ap.parse_args()
    if args.self_check:
        return run_self_check()
    bdfs = args.bdf if args.bdf else ["0000:b3:00.0"]

    taint = int(Path("/proc/sys/kernel/tainted").read_text().strip())
    if taint & 128:
        print(f"ABORT: host kernel has oops taint bit set ({taint})")
        return 1

    tag = "-".join(b.replace(":", "_").replace(".", "_") for b in bdfs) + f"-{args.driver}"
    out_dir = OUT / tag
    out_dir.mkdir(parents=True, exist_ok=True)
    initramfs_path = out_dir / "initramfs.cpio.gz"
    log_out = ROOT / f"reports/vfio-guest-{tag}.log"
    report_out = ROOT / f"reports/vfio-guest-{tag}.json"

    for bdf in bdfs:
        ensure_vfio_bound(bdf, force_unbind=args.force_unbind)
    build_initramfs(args.cmd, args.modparams, args.driver, out_dir, initramfs_path)

    hole64_gb = max(64, 64 * len(bdfs))
    ram_mb = max(4096, 2048 * len(bdfs))
    qemu_cmd = [
        "sudo", "-n", "qemu-system-x86_64",
        "-machine", "q35,accel=kvm",
        "-cpu", "host,host-phys-bits=on",
        "-m", str(ram_mb),
        "-smp", "4",
        "-nodefaults",
        "-display", "none",
        "-serial", "stdio",
        "-monitor", "none",
        "-no-reboot",
        "-nic", "none",
        "-global", f"q35-pcihost.pci-hole64-size={hole64_gb}G",
    ]
    if len(bdfs) >= 2:
        # Place all multi-GPU VFIO devices behind a common virtual PCIe switch so
        # direct PCIe BAR1 P2P is supported across every GPU pair in stock & Rust drivers.
        qemu_cmd += [
            "-device", "pcie-root-port,id=rp0,slot=1,chassis=1",
            "-device", "x3130-upstream,id=sw_up,bus=rp0",
        ]
        for idx, bdf in enumerate(bdfs):
            slot = idx + 1
            qemu_cmd += [
                "-device", f"xio3130-downstream,id=sw_dn{idx},bus=sw_up,slot={slot},chassis={slot + 1}",
                "-device", build_vfio_device_arg(bdf, f"sw_dn{idx}", rombar_off=args.rombar_off, romfile=args.romfile),
            ]
    else:
        for idx, bdf in enumerate(bdfs):
            slot = idx + 1
            qemu_cmd += [
                "-device", f"pcie-root-port,id=rp{idx},slot={slot},chassis={slot}",
                "-device", build_vfio_device_arg(bdf, f"rp{idx}", rombar_off=args.rombar_off, romfile=args.romfile),
            ]
    qemu_cmd += [
        "-virtfs", f"local,path={ROOT},mount_tag=repo,security_model=none",
        "-virtfs", "local,path=/usr,mount_tag=hostusr,security_model=none,readonly=on",
        "-kernel", str(VMLINUZ),
        "-initrd", str(initramfs_path),
        "-append", "console=ttyS0 rdinit=/init panic=-1 nokaslr pci=realloc",
    ]

    t0 = time.monotonic()
    timed_out = False
    try:
        proc = subprocess.run(qemu_cmd, capture_output=True, text=True, timeout=args.timeout)
        out = proc.stdout + proc.stderr
        rc = proc.returncode
    except subprocess.TimeoutExpired as e:
        timed_out = True
        out = (e.stdout or b"").decode(errors="replace") + (e.stderr or b"").decode(errors="replace")
        rc = None
    elapsed_ms = round((time.monotonic() - t0) * 1000.0, 1)

    log_out.write_text(out)
    run_rc = None
    suite_json = None
    for line in out.splitlines():
        s = line.strip()
        if "NV_RS_VFIO_RUN_END rc=" in s:
            tail = s.split("NV_RS_VFIO_RUN_END rc=", 1)[1].split()[0]
            try:
                run_rc = int(tail)
            except ValueError:
                pass
        elif s.startswith("{") and s.endswith("}") and '"passed":' in s:
            try:
                suite_json = json.loads(s)
            except json.JSONDecodeError:
                pass

    clean_unload = evaluate_clean_unload(args.driver, out)
    rmmod_ok = "NV_RS_VFIO_RMMOD_OK" in out
    passed = (not timed_out) and (rc == 0) and (run_rc == 0) and rmmod_ok and clean_unload and (
        suite_json is None or suite_json.get("passed") is True
    )
    report = {
        "passed": passed,
        "bdf": bdfs[0] if len(bdfs) == 1 else ",".join(bdfs),
        "bdfs": bdfs,
        "driver": args.driver,
        "elapsed_ms": elapsed_ms,
        "timed_out": timed_out,
        "qemu_rc": rc,
        "guest_run_rc": run_rc,
        "rmmod_ok": rmmod_ok,
        "clean_unload": clean_unload,
        "suite_result": suite_json,
        "log": str(log_out),
    }
    report_out.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
