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
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Sequence, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parent))
from guest_firmware import efi_pflash_args

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "target/vm-vfio"
FS = OUT / "root"
VMLINUZ = ROOT / "target/vm/vmlinuz"
INITRAMFS = OUT / "initramfs.cpio.gz"
LOG_OUT = ROOT / "reports/vfio-guest-serial.log"
REPORT_OUT = ROOT / "reports/vfio-guest-result.json"

# This leg runs on oldbox, whose only passable card is the RTX A6000 (GA102). The geodd03 V100 default
# is gone because the leg moved to guests on this machine; --bdf and NV_RS_VM_BDF still override.
DEFAULT_BDF = "0000:0e:00.0"


def resolve_default_bdfs(env: Optional[dict] = None) -> List[str]:
    """Passthrough BDFs from NV_RS_VM_BDF (comma or space separated), else this host's card."""
    raw = (env if env is not None else os.environ).get("NV_RS_VM_BDF", "")
    parts = [p for p in re.split(r"[,\s]+", raw) if p]
    return parts or [DEFAULT_BDF]


def resolve_kernel_image(kbase: Path, env: Optional[dict] = None, build_link: Optional[Path] = None,
                         boot_dir: Path = Path("/boot")) -> Optional[Path]:
    """Guest kernel image: build_initramfs.sh's order, plus the kernel build tree.

    The installed image on this host is in the ESP, which is root-only, so the copy QEMU can
    read is the build tree's `arch/x86/boot/bzImage` reached through the module tree's `build`
    symlink. QEMU loads that as a bzImage: the EFI stub keeps the legacy boot header.
    """
    e = env if env is not None else os.environ
    if e.get("NV_RS_VMLINUZ"):
        return Path(e["NV_RS_VMLINUZ"])
    for cand in (kbase / "vmlinuz", boot_dir / f"vmlinuz-{kbase.name}"):
        if cand.exists():
            return cand
    link = build_link if build_link is not None else kbase / "build"
    if link.exists():
        cand = Path(os.path.realpath(link)) / "arch/x86/boot/bzImage"
        if cand.exists():
            return cand
    return None

# Only needed when --extra-blk is used; missing (built-in) entries are skipped.
OPTIONAL_KMODS = [
    ("virtio", "kernel/drivers/virtio/virtio.ko"),
    ("virtio_ring", "kernel/drivers/virtio/virtio_ring.ko"),
    ("virtio_pci", "kernel/drivers/virtio/virtio_pci.ko"),
    ("virtio_blk", "kernel/drivers/block/virtio_blk.ko"),
]

KMODS_ORDER = [
    # The 9p shares ride on virtio and busybox insmod resolves no dependencies, so the virtio chain
    # must be staged and loaded before 9pnet_virtio. A kernel that builds virtio in skips these as
    # builtin; on a kernel that builds them as modules the 9p mount fails without them (the guest then
    # sees no /usr share and reports the driver's tools as "not found").
    ("virtio_ring", "kernel/drivers/virtio/virtio_ring.ko", True),
    ("virtio", "kernel/drivers/virtio/virtio.ko", True),
    ("virtio_pci_modern_dev", "kernel/drivers/virtio/virtio_pci_modern_dev.ko", True),
    ("virtio_pci", "kernel/drivers/virtio/virtio_pci.ko", True),
    ("netfs", "kernel/fs/netfs/netfs.ko", True),
    ("fscache", "kernel/fs/fscache/fscache.ko", False),  # merged into netfs in Linux 6.8+
    ("9pnet", "kernel/net/9p/9pnet.ko", True),
    ("9pnet_virtio", "kernel/net/9p/9pnet_virtio.ko", True),
    ("9p", "kernel/fs/9p/9p.ko", True),
]

# Stock `nvidia.ko` (580.x) links against the kernel's ECDH helpers for its SPDM/confidential
# computing code (`crypto_ecdh_shared_secret`, `ecc_*`). Distribution kernels such as Ubuntu's
# build them as modules, so the stock arm stages them (when not built in) ahead of nvidia.ko.
STOCK_KMODS = [
    ("ecc", "kernel/crypto/ecc.ko"),
    ("ecdh_generic", "kernel/crypto/ecdh_generic.ko"),
]

# The stock driver modules as installed for the running kernel. On this host they are compressed
# and busybox insmod cannot decompress, so the runner stages decompressed copies into /kmods.
STOCK_DRIVER_KMODS = ["video/nvidia.ko", "video/nvidia-uvm.ko"]

def resolve_host_kmod(kbase: Path, rel: str) -> Path | None:
    """Locate a host kernel module whether uncompressed (.ko) or compressed (.ko.zst/.xz/.gz)."""
    for suffix in ("", ".zst", ".xz", ".gz"):
        cand = kbase / f"{rel}{suffix}"
        if cand.exists():
            return cand
    return None


def stage_kmod(src: Path, dst_dir: Path, mod_name: str) -> Path:
    """Copy or decompress a host kernel module into dst_dir as <mod_name>.ko for busybox insmod."""
    dst = dst_dir / f"{mod_name}.ko"
    if src.suffix == ".ko":
        shutil.copy2(src, dst)
    elif src.suffix == ".zst":
        subprocess.run(["zstd", "-d", "-q", "-f", str(src), "-o", str(dst)], check=True, timeout=30)
    elif src.suffix == ".xz":
        with dst.open("wb") as out_f:
            subprocess.run(["xz", "-d", "-c", str(src)], stdout=out_f, check=True, timeout=30)
    elif src.suffix == ".gz":
        with dst.open("wb") as out_f:
            subprocess.run(["gzip", "-d", "-c", str(src)], stdout=out_f, check=True, timeout=30)
    else:
        raise ValueError(f"Unsupported kernel module compression suffix: {src}")
    return dst


def check_clean_unload(out: str, driver: str) -> bool:
    """Verify clean driver teardown for pre-GSP (GV100/Maxwell/Pascal) and GSP-RM GPUs."""
    return evaluate_clean_unload(driver, out)


def is_guest_cmdline(args: Sequence[str], bdf: str) -> bool:
    """Whether a process command line is a QEMU guest holding the passed-through device `bdf`.

    Only the guest binary itself matches, not a process that merely mentions the BDF, so the cleanup
    cannot stop an unrelated process.
    """
    if not args:
        return False
    return os.path.basename(args[0]).startswith("qemu") and any(bdf in a for a in args)


def stray_guest_pids(bdf: str, proc_root: Path = Path("/proc")) -> List[int]:
    """Pids of QEMU guests still running with `bdf` passed through.

    A guest launched through sudo survives the launcher's subprocess timeout: killing `sudo` does not
    kill its child, so the orphan keeps the IOMMU group open and the next run fails with
    "Could not open '/dev/vfio/<group>': Device or resource busy".
    """
    pids: List[int] = []
    try:
        entries = list(proc_root.iterdir())
    except OSError:
        return pids
    for entry in entries:
        if not entry.name.isdigit():
            continue
        try:
            raw = (entry / "cmdline").read_bytes()
        except OSError:
            continue
        args = [a.decode(errors="replace") for a in raw.split(b"\0") if a]
        if is_guest_cmdline(args, bdf):
            pids.append(int(entry.name))
    return pids


def stop_stray_guest(bdf: str, proc_root: Path = Path("/proc"),
                     kill=subprocess.run) -> List[int]:
    """Stop a guest still holding `bdf` and return the pids it stopped."""
    pids = stray_guest_pids(bdf, proc_root)
    if not pids:
        return []
    kill(["sudo", "-n", "kill"] + [str(p) for p in pids], check=False, timeout=20)
    return pids


def vfio_group_node(bdf: str, sys_root: Path = Path("/sys"),
                    vfio_root: Path = Path("/dev/vfio")) -> Optional[Path]:
    """The `/dev/vfio/<group>` node QEMU must open to use `bdf`, or None if the group is unreadable."""
    link = sys_root / "bus/pci/devices" / bdf / "iommu_group"
    try:
        group = link.resolve().name
    except OSError:
        return None
    return vfio_root / group


def qemu_launcher(bdfs: Sequence[str], kvm: Path = Path("/dev/kvm"),
                  sys_root: Path = Path("/sys"), vfio_root: Path = Path("/dev/vfio")) -> List[str]:
    """How to invoke QEMU for a guest run: unprivileged when the user can open what the guest needs.

    `/dev/kvm` is group-accessible (root:kvm) and the running user is in `kvm`, so KVM alone does not need
    root. The vfio group node does: udev grants no group for it (`50-udev-default.rules` only sets the
    container node `/dev/vfio/vfio` to 0666), so `/dev/vfio/<group>` is 0600 root:root and a guest with a
    passed-through device still needs root unless a udev rule or group membership is added. A guest with no
    passed-through device (the EDU test) runs as the user.
    """
    if not os.access(kvm, os.R_OK | os.W_OK):
        return ["sudo", "-n", "qemu-system-x86_64"]
    for bdf in bdfs:
        node = vfio_group_node(bdf, sys_root, vfio_root)
        if node is None or not os.access(node, os.R_OK | os.W_OK):
            return ["sudo", "-n", "qemu-system-x86_64"]
    return ["qemu-system-x86_64"]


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


def target_gpu_dev_nodes(
    bdf: str,
    dev_root: Path = Path("/dev"),
    proc_root: Path = Path("/proc"),
    sys_root: Path = Path("/sys"),
) -> list[str]:
    """Resolve device nodes belonging to the target GPU `bdf`.

    Resolves the GPU's exact `/dev/nvidia<minor>` from `/proc/driver/nvidia/gpus/<bdf>/information`
    and its DRM nodes from `/sys/bus/pci/devices/<bdf>/drm` and `/dev/dri/by-path/pci-<bdf>-*`,
    avoiding false rejections when another GPU on a multi-GPU host is busy. Shared control nodes
    (`/dev/nvidiactl`, `/dev/nvidia-modeset`, `/dev/nvidia-uvm*`) are included only when `bdf` is
    the sole NVIDIA GPU under `/proc/driver/nvidia/gpus` (e.g. an Optimus laptop).
    """
    nodes: list[str] = []
    seen: set[str] = set()

    def add_node(path: Path) -> None:
        if not (path.is_char_device() or path.is_file()):
            return
        resolved = str(path.resolve())
        if resolved not in seen:
            seen.add(resolved)
            nodes.append(resolved)

    gpus_dir = proc_root / "driver/nvidia/gpus"
    gpu_dirs = sorted(p for p in gpus_dir.iterdir() if p.is_dir()) if gpus_dir.exists() else []
    target_info: Path | None = None
    for gd in gpu_dirs:
        if gd.name.lower() == bdf.lower():
            candidate = gd / "information"
            if candidate.is_file():
                target_info = candidate
            break

    minor_found = False
    if target_info is not None:
        m = re.search(r"^\s*Device Minor:\s*(\d+)\s*$", target_info.read_text(errors="replace"), re.M)
        if m:
            minor_found = True
            add_node(dev_root / f"nvidia{m.group(1)}")

    # Target GPU's DRM card/render nodes from sysfs and /dev/dri/by-path.
    sys_drm = sys_root / "bus/pci/devices" / bdf / "drm"
    if sys_drm.exists():
        for entry in sorted(sys_drm.iterdir()):
            if entry.name.startswith(("card", "renderD")):
                add_node(dev_root / "dri" / entry.name)
    by_path = dev_root / "dri/by-path"
    if by_path.exists():
        for p in sorted(by_path.glob(f"pci-{bdf}-*")):
            add_node(p)

    # Include shared NVIDIA control/modeset nodes only when this is the sole NVIDIA GPU
    # (on multi-GPU hosts, another GPU's client legitimately holds /dev/nvidiactl).
    if len(gpu_dirs) == 1 and target_info is not None:
        for shared in ("nvidiactl", "nvidia-modeset", "nvidia-uvm", "nvidia-uvm-tools"):
            add_node(dev_root / shared)
    elif not minor_found and not gpu_dirs and dev_root.exists():
        # Procfs unavailable: fall back conservatively to all nvidia* nodes if no minor was resolved.
        for p in sorted(dev_root.glob("nvidia*")):
            add_node(p)

    return nodes


def check_no_active_gpu_clients(
    bdf: str,
    dev_root: Path = Path("/dev"),
    proc_root: Path = Path("/proc"),
    sys_root: Path = Path("/sys"),
) -> None:
    """Refuse to unbind a GPU from stock nvidia while host clients hold its device nodes.

    Stock nvidia.ko's nv_pci_remove() waits indefinitely while nvl->usage_count != 0.
    Checking the target GPU's resolved `/dev/nvidia<minor>` and DRI nodes prevents hanging
    unbind without blocking on clients attached to a different GPU on multi-GPU hosts.
    """
    nodes = target_gpu_dev_nodes(bdf, dev_root=dev_root, proc_root=proc_root, sys_root=sys_root)
    if not nodes:
        return
    is_root = os.geteuid() == 0
    if is_root:
        cmd = ["fuser", "-v", *nodes]
        clean_rc = 1
    else:
        # Run fuser as root so other users' GPU processes cannot be hidden by /proc permissions.
        # Map fuser's exit code 1 ("no processes found") to sentinel 42 so a sudo failure (which
        # also exits 1) can never be mistaken for an idle GPU.
        cmd = [
            "sudo",
            "-n",
            "--",
            "sh",
            "-c",
            'fuser -v "$@"; rc=$?; if [ "$rc" -eq 0 ]; then exit 0; elif [ "$rc" -eq 1 ]; then exit 42; else exit "$rc"; fi',
            "fuser-check",
            *nodes,
        ]
        clean_rc = 42
    try:
        res = subprocess.run(
            cmd,
            text=True,
            capture_output=True,
            timeout=15,
            check=False,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        raise RuntimeError(f"cannot verify active clients before unbinding {bdf}: {exc}") from exc
    if res.returncode == 0:
        detail = (res.stdout + res.stderr).strip()
        raise RuntimeError(
            f"refusing to unbind {bdf} from stock nvidia while processes hold GPU nodes:\n{detail}"
        )
    if res.returncode != clean_rc:
        detail = (res.stdout + res.stderr).strip()
        raise RuntimeError(
            f"cannot guarantee complete GPU client visibility before unbinding {bdf} "
            f"(exit code {res.returncode}): {detail}"
        )


def bound_driver(bdf: str, sys_root: Path = Path("/sys")) -> str | None:
    """Name of the driver currently bound to `bdf`, or None when the device is unbound.

    `sys_root` is injectable so the lookup can be tested against a synthetic sysfs tree."""
    link = sys_root / "bus/pci/devices" / bdf / "driver"
    if not link.exists():
        return None
    return link.resolve().name


# Dependents before the module they depend on, so a plan can be executed in list order.
# nvidia_uvm, nvidia_peermem and nvidia_drm depend on nvidia; nvidia depends on nvidia_modeset.
HOST_DRIVER_MODULES = ["nvidia_uvm", "nvidia_peermem", "nvidia_drm", "nvidia_rs", "nvidia", "nvidia_modeset"]


def module_present(name: str, sys_root: Path = Path("/sys")) -> bool:
    """Whether a driver module is loaded on the host.

    A driver can create a sysfs alias for a name it does not own: nvidia_rs links
    `/sys/module/nvidia_uvm` to its own kobject so CUDA's `initstate` check passes
    (`kernel-open/nvidia/uvm_node.c:718-724`). A symlink there is an alias, not a loaded module, so it is
    not present here, and its `refcnt` is the aliasing driver's, not a module that could be unloaded."""
    entry = sys_root / "module" / name
    return entry.is_dir() and not entry.is_symlink()


def module_refcount(name: str, sys_root: Path = Path("/sys")) -> Optional[int]:
    """Module refcount, or None when the module is not loaded or refcnt cannot be read."""
    refcnt = sys_root / "module" / name / "refcnt"
    if not refcnt.exists():
        return None
    try:
        return int(refcnt.read_text().strip())
    except ValueError:
        return None


def stuck_nvidia_processes(proc_root: Path = Path("/proc")) -> List[Tuple[int, str, str]]:
    """Processes in uninterruptible sleep (state D) whose name looks like the driver's.

    The 2026-11-19 incident left `nv_open_q` in state D holding the driver's locks; unloading a
    module while such a task exists is what turned that into a reboot that never happened.
    `proc_root` is injectable so the scan is testable without the host's /proc."""
    stuck = []
    for entry in sorted(proc_root.iterdir()):
        if not entry.name.isdigit() or not entry.is_dir():
            continue
        stat = entry / "stat"
        if not stat.is_file():
            continue
        try:
            text = stat.read_text()
        except OSError:
            continue
        # comm is between the first '(' and the last ')', so it can contain spaces
        # and parentheses; the state is the first token after the closing ')'.
        start = text.find("(")
        end = text.rfind(")")
        if start < 0 or end <= start:
            continue
        comm = text[start + 1:end]
        rest = text[end + 1:].split()
        if not rest:
            continue
        state = rest[0]
        if state == "D" and re.search(r"nvidia|nv_open", comm):
            stuck.append((int(entry.name), comm, state))
    return stuck


def plan_host_unload(sys_root: Path = Path("/sys")) -> List[Tuple[str, str]]:
    """(module, action) plan for the host's driver modules, in executable order.

    `action` is "rmmod", "alias" or "refuse: <reason>". A module with a non-zero refcount is refused
    rather than forced: forcing one is what leaves a driver holding locks inside an unkillable task. A
    module whose refcnt cannot be read is refused too, so the plan never guesses. A sysfs alias is
    recorded as "alias": nothing is loaded under that name, so there is nothing to unload."""
    plan = []
    for name in HOST_DRIVER_MODULES:
        if (sys_root / "module" / name).is_symlink():
            plan.append((name, "alias"))
            continue
        if not module_present(name, sys_root):
            continue
        rc = module_refcount(name, sys_root)
        if rc is None:
            plan.append((name, "refuse: refcnt unreadable"))
        elif rc > 0:
            plan.append((name, f"refuse: refcnt={rc}"))
        else:
            plan.append((name, "rmmod"))
    return plan

def ensure_vfio_bound(bdf: str, *, force_unbind: bool = False, unload_modules: bool = True,
                      sys_root: Path = Path("/sys"), timeout_s: int = 90) -> List[Tuple[str, str]]:
    """Put every member of `bdf`'s IOMMU group on vfio-pci, unloading host driver modules first.

    The unload comes before any unbind: unbinding a device from a driver that is still live on it
    is the path that crashed this host twice. A module that will not unload is a stop signal, not
    something to work around, so this raises instead of forcing; `force_unbind` only permits the
    unbind of a driver that is no longer live on the device. Returns the (module, action) plan it
    executed, so the caller can report what it changed on the host."""
    iommu_dir = sys_root / "bus/pci/devices" / bdf / "iommu_group" / "devices"
    if not iommu_dir.exists():
        raise RuntimeError(f"{bdf} has no IOMMU group (is amd_iommu=on / intel_iommu=on active?)")
    members = validate_iommu_group(bdf, [p.name for p in iommu_dir.iterdir()])

    actions: List[Tuple[str, str]] = []
    if unload_modules:
        for name, action in plan_host_unload(sys_root):
            actions.append((name, action))
            if action == "alias":
                continue
            if action != "rmmod":
                if not force_unbind:
                    raise RuntimeError(f"refusing to pass {bdf}: module {name} {action}")
                continue
            sh(f"sudo -n timeout {timeout_s} rmmod {name} >/dev/null")

    # Check whether any member is still bound to stock `nvidia` while processes hold target GPU nodes.
    if not force_unbind:
        for dev in members:
            if bound_driver(dev, sys_root) == "nvidia":
                check_no_active_gpu_clients(dev)

    for dev in members:
        drv = bound_driver(dev, sys_root)
        if drv == "vfio-pci":
            continue
        if drv in ("nvidia", "nvidia_rs") and not force_unbind:
            raise RuntimeError(f"refusing to pass {bdf}: {dev} is still bound to {drv}")
        if drv is not None:
            sh(f"echo {dev} | sudo tee /sys/bus/pci/drivers/{drv}/unbind >/dev/null")

        if not (sys_root / "bus/pci/drivers/vfio-pci").exists():
            # The driver directory this bind writes to does not exist until the module is
            # loaded, and a host that has never used passthrough will not have it loaded.
            sh("sudo -n modprobe vfio-pci")
        sh(f"echo vfio-pci | sudo tee /sys/bus/pci/devices/{dev}/driver_override >/dev/null")
        try:
            sh(f"echo {dev} | sudo tee /sys/bus/pci/drivers/vfio-pci/bind >/dev/null")
        except subprocess.CalledProcessError:
            # Writing driver_override can make the driver core bind the device on its own, in
            # which case the explicit bind returns EBUSY even though the device is where we
            # want it. Only re-raise if it really did not end up on vfio-pci.
            if bound_driver(dev, sys_root) != "vfio-pci":
                raise
    return actions

def stage_busybox(fs: Path, src: Path | None = None) -> None:
    """Copy busybox into the initramfs and, when it is dynamically linked (Debian's is),
    stage its ELF interpreter and shared libraries too. Without this the kernel cannot exec
    /init and panics with "Failed to execute /init (error -2)".

    `src` is overridable so the staging behaviour is unit-testable without touching the
    host's own busybox."""
    if src is None:
        src = Path("/usr/bin/busybox")
        if not src.exists():
            src = Path("/bin/busybox")
    src = Path(src)
    (fs / "bin").mkdir(parents=True, exist_ok=True)
    dst = fs / "bin/busybox"
    shutil.copy2(src, dst)
    try:
        # ldd localises its "not a dynamic executable" message (e.g. German "Das Programm ist
        # nicht dynamisch gelinkt"); force the C locale so the static-binary check below matches.
        ldd = subprocess.run(
            ["ldd", str(src)],
            capture_output=True,
            text=True,
            timeout=30,
            env={**os.environ, "LC_ALL": "C", "LANGUAGE": "C"},
        )
    except (OSError, subprocess.SubprocessError) as exc:
        raise RuntimeError(f"failed to inspect busybox dependencies with ldd for {src}: {exc}") from exc
    out = ldd.stdout or ""
    err = ldd.stderr or ""
    combined = f"{out}\n{err}"
    if "not a dynamic executable" in combined or "statically linked" in combined:
        return
    if ldd.returncode != 0:
        raise RuntimeError(
            f"ldd failed while inspecting busybox {src} (exit {ldd.returncode}): {combined.strip()}"
        )
    libs = []
    for line in out.splitlines():
        if "=> not found" in line:
            raise RuntimeError(f"unresolved library required by busybox: {line.strip()}")
        for tok in line.split():
            if tok.startswith("/"):
                libs.append(tok)
    for lib in libs:
        real = Path(lib)
        if not real.exists():
            raise RuntimeError(f"missing library required by busybox: {lib}")
        target = fs / lib.lstrip("/")
        # fs/lib and fs/lib64 are symlinks into usr/, so create the resolved parent.
        Path(os.path.realpath(target.parent)).mkdir(parents=True, exist_ok=True)
        if not target.exists():
            shutil.copy2(Path(os.path.realpath(real)), target)


def stock_drm_preload_line(kver: str) -> str:
    """The `insmod drm.ko` that must precede stock `nvidia.ko`.

    Best-effort on purpose: CONFIG_DRM is built in on PVE and several distro kernels, so
    `drm.ko` does not exist there, and a hard `insmod ... && \\` chain aborts the whole stock
    arm before `nvidia.ko` is ever tried."""
    return f"insmod /usr/lib/modules/{kver}/kernel/drivers/gpu/drm/drm.ko 2>/dev/null || true"


def resolve_host_kmod_kind(kbase: Path, rel_ko: str, builtin_lines: Optional[set[str]] = None) -> Tuple[str, Optional[Path]]:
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
    for bad in (
        "unload: falcon reset failed",
        "unload: GSP mailbox0",
        "unload: BAR0 reads all-ones",
        "GSP-RM not confirmed stopped",
    ):
        if bad in serial_log:
            return False
    if "NV_RS_VFIO_RMMOD_OK" not in serial_log:
        return False
    # Only enforce GV100 GR teardown sentinel `4752001a 00000000` when GV100 GR bring-up ran.
    if "bringup note 475200" in serial_log:
        return "4752001a 00000000" in serial_log
    return True


def build_initramfs(guest_cmd: str, extra_modparams: str, driver: str, out_dir: Path, initramfs_path: Path, mount_block: str = "", stage_virtio: bool = False) -> None:
    fs = out_dir / "root"
    if fs.exists():
        shutil.rmtree(fs)
    for d in ("bin", "dev", "etc", "proc", "sys", "tmp", "usr", "repo", "run", "kmods"):
        (fs / d).mkdir(parents=True, exist_ok=True)
    for link_name, target in (("lib", "usr/lib"), ("lib64", "usr/lib64"), ("sbin", "usr/sbin")):
        (fs / link_name).symlink_to(target)

    stage_busybox(fs)
    shutil.copy2("/etc/ld.so.cache", fs / "etc/ld.so.cache")

    kver = os.uname().release
    kbase = Path(f"/lib/modules/{kver}")
    builtin_file = kbase / "modules.builtin"
    builtin_lines = set(builtin_file.read_text().splitlines()) if builtin_file.exists() else set()
    premount_kmods: List[str] = []
    for mod_name, rel, required in KMODS_ORDER:
        kind, src = resolve_host_kmod_kind(kbase, rel, builtin_lines)
        if kind == "builtin":
            continue
        if kind == "missing" or src is None:
            if required:
                raise FileNotFoundError(
                    f"Missing host kernel module: {kbase / rel} (also checked .zst/.xz/.gz/builtin)"
                )
            continue
        ko_name = f"{mod_name}.ko"
        stage_host_kmod(kind, src, fs / "kmods" / ko_name)
        premount_kmods.append(ko_name)
    if driver == "stock":
        for mod_name, rel in STOCK_KMODS:
            kind, src = resolve_host_kmod_kind(kbase, rel, builtin_lines)
            if kind not in ("builtin", "missing") and src is not None:
                ko_name = f"{mod_name}.ko"
                stage_host_kmod(kind, src, fs / "kmods" / ko_name)
                premount_kmods.append(ko_name)
        # The driver modules themselves, decompressed: busybox insmod cannot read a .ko.gz, so
        # the installed copies under <kbase>/video must be staged, not mounted through 9p.
        # They are staged but NOT insmod'ed here: the stock driver reads its GSP firmware through
        # the 9p-mounted /usr (/lib is a symlink to usr/lib), so a driver module insmod'ed before the
        # mounts fails with "Direct firmware load ... failed with error -2", and a second insmod in
        # the load block then reports "File exists". The load block insmod'es them after the mounts.
        for rel in STOCK_DRIVER_KMODS:
            kind, src = resolve_host_kmod_kind(kbase, rel, builtin_lines)
            if kind in ("builtin", "missing") or src is None:
                continue
            stage_host_kmod(kind, src, fs / "kmods" / f"{Path(rel).stem}.ko")
    if stage_virtio:
        # --extra-blk: the guest needs virtio_blk (and its deps) before it can mount the disk.
        # Absent on kernels that build these in, which is why each is best-effort.
        for mod_name, rel in OPTIONAL_KMODS:
            kind, src = resolve_host_kmod_kind(kbase, rel, builtin_lines)
            if kind not in ("builtin", "missing") and src is not None:
                stage_host_kmod(kind, src, fs / "kmods" / f"{mod_name}.ko")

    kernel_image = resolve_kernel_image(kbase)
    if kernel_image is None:
        VMLINUZ.parent.mkdir(parents=True, exist_ok=True)
        sh(f"sudo -n cat /boot/vmlinuz-{kver} > {VMLINUZ}")
    elif kernel_image != VMLINUZ:
        # The build tree's bzImage is the only copy this user can read; QEMU loads it as a
        # bzImage, so a copy is cheaper than a sudo read on every build.
        VMLINUZ.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(kernel_image, VMLINUZ)

    kmod_insmod_lines = "\n".join(f"insmod /kmods/{name}" for name in premount_kmods)

    if driver == "stock":
        load_block = f"""
STOCK_DIR="/kmods"
[ -f "$STOCK_DIR/nvidia.ko" ] || STOCK_DIR="/usr/lib/modules/{kver}/updates/dkms"
[ -f "$STOCK_DIR/nvidia.ko" ] || STOCK_DIR="/repo/target/stock-580-kmods"
{stock_drm_preload_line(kver)}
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
if insmod /repo/kernel-open/nvidia_rs.ko pci_target="$GPU_BDFS" runtime_engines=1 compat_chardev_major=1 {extra_modparams}; then
    echo "NV_RS_VFIO_INSMOD_OK $GPU_BDFS"
else
    echo "NV_RS_VFIO_INSMOD_FAIL $GPU_BDFS"
    dmesg | tail -n 40
    poweroff -f
fi

# /dev/nvidia* nodes: with compat_chardev_major=1 the model publishes the stock-major nodes
# itself (/dev/nvidiactl = 195:255, /dev/nvidia<N> = 195:N). NVML's device-file management compares
# each node against major 195, so a bind mount on those paths makes it try to recreate the node and
# unlink of a mount point fails (EBUSY), which is what stopped NVML from initializing. Only the
# nodes the model does not publish under the stock names - its own UVM and modeset misc devices -
# are exposed here.
touch /dev/nvidia-uvm
mount --bind /dev/nvidia-rs-uvm /dev/nvidia-uvm
if [ -e /dev/nvidia-rs-modeset ]; then
    touch /dev/nvidia-modeset
    mount --bind /dev/nvidia-rs-modeset /dev/nvidia-modeset
fi

# No /proc/driver overlay: the model publishes its own params, registry, version,
# gpu-prio, gpus/<bdf>/information and the capability entries, and an overlay over /proc/driver
# hides them, which is what stopped userspace from reading the capability entries (see
# docs/tests/caps-node-and-device-file-modify.md).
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
{mount_block}
mount -t 9p -o trans=virtio,version=9p2000.L,msize=1048576 repo /repo
export PATH="/bin:/usr/bin:/usr/sbin"
export LD_LIBRARY_PATH="/usr/lib64:/usr/lib/x86_64-linux-gnu:/usr/local/cuda/lib64"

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
dmesg | grep -E 'nvidia_rs|ga10x|NVRM|4752001a|BUG|Oops' | tail -n 120
sync
poweroff -f
"""
    init_path = fs / "init"
    init_path.write_text(init_script)
    init_path.chmod(0o755)
    sh(f"(cd {fs} && find . -print0 | cpio --null -o -H newc 2>/dev/null | gzip -n -1 > {initramfs_path})")


DEFAULT_PHYS_BITS_LIMIT = 39
DEFAULT_GUEST_CPU = f"host,host-phys-bits=on,host-phys-bits-limit={DEFAULT_PHYS_BITS_LIMIT}"


IORESOURCE_PREFETCH = 0x2000
IORESOURCE_MEM_64 = 0x100000


def bar_sizes_mib(bdf: str, sys_root: Path = Path("/sys")) -> List[Tuple[int, int]]:
    """(size in MiB, resource flags) per BAR of `bdf`, as the host kernel sized them (sysfs `resource`)."""
    path = sys_root / "bus/pci/devices" / bdf / "resource"
    try:
        lines = path.read_text().splitlines()
    except OSError:
        return []
    out: List[Tuple[int, int]] = []
    for line in lines:
        parts = line.split()
        if len(parts) < 3:
            continue
        try:
            start, end, flags = int(parts[0], 16), int(parts[1], 16), int(parts[2], 16)
        except ValueError:
            continue
        out.append(((end - start + 1) // (1024 * 1024), flags))
    return out


def required_efi_hole64_gb(bdfs: Sequence[str], hole64_gb: int, sys_root: Path = Path("/sys")) -> int:
    """The 64-bit PCI hole an EFI guest needs, in GiB.

    OVMF sizes the 64-bit window from the fw_cfg value, which QEMU only writes when it differs from its
    default, and the window must hold every 64-bit prefetchable BAR of the passed-through card. Measured on
    the A6000 (BAR1 64 GiB, BAR3 32 MiB): with QEMU's default 64G the window came out 4 GiB, so neither BAR
    could be assigned - the stock arm failed its probe with `BAR1 is 0M @ 0x0` and the model's workloads
    failed with GSP-RM boot not confirmed. With a window larger than the BAR sum, BAR1 landed at
    0xc000000000 and both arms ran. The loader path is not affected: the kernel gets the hole from the
    loader's memory map and assigns BAR1 there.
    """
    sizes = [(size, flags) for bdf in bdfs for size, flags in bar_sizes_mib(bdf, sys_root)
             if size > 0 and (flags & IORESOURCE_MEM_64) and (flags & IORESOURCE_PREFETCH)]
    if not sizes:
        return hole64_gb
    total = sum(s for s, _ in sizes)
    largest = max(s for s, _ in sizes)
    # The largest 64-bit BAR must sit on its own alignment boundary inside the window, so the window has to
    # hold the sum plus one alignment gap, plus slack. Measured: a window exactly the size of the BAR sum
    # (66 GiB for the A6000) still failed with `can't assign; no space`, while 128 GiB placed BAR1 at
    # 0x1000000000 and the arms ran.
    return max(hole64_gb, (total + largest + 1024) // 1024)


def required_guest_phys_bits(*, ram_mb: int = 4096, hole64_gb: int = 64) -> int:
    """Minimum guest physical address width needed for RAM + aligned 64-bit PCI hole.

    Clamped to at least 39 bits (512 GiB) so single/small-GPU guests fit inside a 39-bit
    host DMAR aperture, while expanding automatically for large multi-GPU guests (e.g.
    8 GPUs -> 512 GiB PCI hole + 16 GiB RAM -> 40 bits / 1024 GiB)."""
    ram_gb = (max(0, ram_mb) + 1023) // 1024
    hole = max(0, hole64_gb)
    if hole > 0:
        # QEMU aligns the 64-bit PCI hole above guest RAM + 4 GiB low MMIO.
        hole_base = ((ram_gb + 4 + hole - 1) // hole) * hole
        top_gb = hole_base + hole
    else:
        top_gb = max(1, ram_gb + 4)
    bits = 30 + (top_gb - 1).bit_length()
    return max(DEFAULT_PHYS_BITS_LIMIT, bits)


def guest_cpu(*, ram_mb: int = 4096, hole64_gb: int = 64) -> str:
    """Guest CPU model for the FW/VM.

    The physical address width is clamped to the host IOMMU aperture by default (39 bits
    for single/small-GPU guests), expanding only when the requested RAM + 64-bit PCI
    window requires more address space (such as 8-GPU guests). With host-phys-bits=on
    alone, q35 places the GPU's 64-bit BARs far above the aperture a 39-bit DMAR
    advertises, and every BAR map then fails with `VFIO_MAP_DMA ... EINVAL`.
    `phys-bits=39` is not a substitute: QEMU only warns about the mismatch and leaves the
    64-bit hole where it was. Override with NV_RS_VM_CPU."""
    override = os.environ.get("NV_RS_VM_CPU")
    if override is not None:
        return override
    limit_bits = required_guest_phys_bits(ram_mb=ram_mb, hole64_gb=hole64_gb)
    return f"host,host-phys-bits=on,host-phys-bits-limit={limit_bits}"


def build_qemu_cmd(
    bdfs: list[str],
    *,
    ram_mb: int,
    hole64_gb: int,
    root: Path,
    extra_args: list[str],
    vmlinuz: Path,
    initramfs: Path,
    cpu: str | None = None,
    rombar_off: bool = True,
    romfile: Optional[str] = None,
    launcher: Sequence[str] = ("qemu-system-x86_64",),
    firmware: Sequence[str] = (),
) -> list[str]:
    """Assemble the QEMU argument list. Pure (no syscalls) so the shape is unit-testable.

    `launcher` is the invocation prefix from `qemu_launcher`; it is passed in rather than decided here so
    this function stays syscall-free.
    """
    qemu_cmd = [
        *launcher,
        "-machine", "q35,accel=kvm",
        "-cpu", cpu or guest_cpu(ram_mb=ram_mb, hole64_gb=hole64_gb),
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
                "-device", build_vfio_device_arg(bdf, f"sw_dn{idx}", rombar_off=rombar_off, romfile=romfile),
            ]
    else:
        for idx, bdf in enumerate(bdfs):
            slot = idx + 1
            qemu_cmd += [
                "-device", f"pcie-root-port,id=rp{idx},slot={slot},chassis={slot}",
                "-device", build_vfio_device_arg(bdf, f"rp{idx}", rombar_off=rombar_off, romfile=romfile),
            ]
    if bdfs:
        # A passed-through display-class device becomes QEMU's primary display, and with
        # -display none that leaves the guest with no console output at all: the run looks like a
        # stall (no error, no markers) rather than a failed boot. Removing the emulated VGA keeps
        # the serial console the console, and the guest boots and prints.
        qemu_cmd += ["-vga", "none"]
    qemu_cmd += list(firmware)
    qemu_cmd += [
        "-virtfs", f"local,path={root},mount_tag=repo,security_model=none",
        "-virtfs", "local,path=/usr,mount_tag=hostusr,security_model=none,readonly=on",
        *extra_args,
        "-kernel", str(vmlinuz),
        "-initrd", str(initramfs),
        "-append", "console=ttyS0 rdinit=/init panic=-1 nokaslr pci=realloc",
    ]
    return qemu_cmd


def _check(cond: bool, msg: str) -> None:
    if not cond:
        raise AssertionError(msg)


def run_self_check() -> int:
    """Offline unit test suite verifying VFIO runner helpers without touching any GPU (-O safe)."""
    # 1. IOMMU group validation: single-device V100 and consumer multifunction GPU pass; unrelated fails.
    _check(validate_iommu_group("0000:b3:00.0", ["0000:b3:00.0"]) == ["0000:b3:00.0"], "single V100 group")
    _check(
        validate_iommu_group(
            "0000:01:00.0",
            ["0000:01:00.1", "0000:01:00.0", "0000:01:00.2", "0000:01:00.3"],
        ) == ["0000:01:00.0", "0000:01:00.1", "0000:01:00.2", "0000:01:00.3"],
        "multifunction consumer GPU group",
    )
    try:
        validate_iommu_group("0000:01:00.0", ["0000:01:00.0", "0000:02:00.0"])
        raise AssertionError("expected unrelated PCI device in IOMMU group to fail")
    except RuntimeError:
        pass

    # 2. QEMU vfio-pci device argument generation with --rombar-off and --romfile.
    _check(build_vfio_device_arg("0000:01:00.0", "rp0") == "vfio-pci,host=0000:01:00.0,bus=rp0", "basic vfio arg")
    _check(
        build_vfio_device_arg("0000:01:00.0", "rp0", rombar_off=True)
        == "vfio-pci,host=0000:01:00.0,bus=rp0,rombar=0",
        "rombar=0 arg",
    )
    _check(
        build_vfio_device_arg("0000:01:00.0", "sw_dn0", rombar_off=True, romfile="/tmp/vbios.rom")
        == "vfio-pci,host=0000:01:00.0,bus=sw_dn0,rombar=0,romfile=/tmp/vbios.rom",
        "romfile arg",
    )
    _check(
        build_vfio_device_arg("0000:01:00.0", "rp0", romfile="/tmp/gpu,backup.rom")
        == "vfio-pci,host=0000:01:00.0,bus=rp0,romfile=/tmp/gpu,,backup.rom",
        "comma-escaped romfile arg",
    )

    # 3. Clean unload verification across GV100, Maxwell/Pascal, GSP-RM, and shutdown/Oops errors.
    _check(
        evaluate_clean_unload("rust", "bringup note 47520001\nbringup note 4752001a 00000000\nNV_RS_VFIO_RMMOD_OK"),
        "GV100 clean unload",
    )
    _check(
        not evaluate_clean_unload("rust", "bringup note 47520001\nNV_RS_VFIO_RMMOD_OK"),
        "GV100 missing teardown sentinel must fail",
    )
    _check(
        evaluate_clean_unload("rust", "Pascal GP102 ready\nNV_RS_VFIO_RMMOD_OK"),
        "Maxwell/Pascal clean unload without GV100 sentinel",
    )
    _check(
        check_clean_unload("Pascal GP102 ready\nNV_RS_VFIO_RMMOD_OK", "rust"),
        "check_clean_unload delegates to unified evaluate_clean_unload",
    )
    _check(
        not evaluate_clean_unload("rust", "ga10x: GSP-RM up\nunload: falcon reset failed\nNV_RS_VFIO_RMMOD_OK"),
        "GSP shutdown error must fail",
    )
    _check(
        not evaluate_clean_unload("rust", "GSP-RM up\nBUG: unable to handle\nNV_RS_VFIO_RMMOD_OK"),
        "kernel BUG must fail",
    )

    # 4. Compressed & built-in kmod resolution + staging.
    with tempfile.TemporaryDirectory() as td:
        kbase = Path(td)
        (kbase / "kernel/net/9p").mkdir(parents=True)
        gz_src = kbase / "kernel/net/9p/9pnet.ko.gz"
        with gzip.open(gz_src, "wb") as f:
            f.write(b"\x7fELFfake-kmod")
        kind, src = resolve_host_kmod_kind(kbase, "kernel/net/9p/9pnet.ko", set())
        _check(kind == "gz" and src == gz_src, "gz kmod resolution")
        out_ko = kbase / "9pnet.ko"
        stage_host_kmod(kind, src, out_ko)
        _check(out_ko.read_bytes() == b"\x7fELFfake-kmod", "gz kmod staging")
        _check(
            resolve_host_kmod_kind(kbase, "kernel/fs/9p/9p.ko", {"kernel/fs/9p/9p.ko"}) == ("builtin", None),
            "builtin kmod resolution",
        )
        _check(
            resolve_host_kmod_kind(kbase, "kernel/fs/missing.ko", set()) == ("missing", None),
            "missing kmod resolution",
        )

    # 5. Active /dev/nvidia* holder scan: detects holders, tolerates vanishing pids, fails closed on errors.
    with tempfile.TemporaryDirectory() as td:
        proc = Path(td)
        # Disappearing process (pid dir without fd/) is tolerated.
        (proc / "100").mkdir()
        # Clean process with non-nvidia fd.
        (proc / "101/fd").mkdir(parents=True)
        os.symlink("/dev/null", proc / "101/fd/0")
        _check(find_nvidia_dev_holders(proc) == [], "clean proc has no holders")

        # Process holding /dev/nvidia0 is detected.
        (proc / "102/fd").mkdir(parents=True)
        (proc / "102/comm").write_text("python3\n")
        os.symlink("/dev/nvidia0", proc / "102/fd/3")
        _check(
            find_nvidia_dev_holders(proc) == [(102, "python3", "/dev/nvidia0")],
            "detect /dev/nvidia0 holder",
        )

        # Exited main thread (empty leader fd/) with live worker thread holding /dev/nvidia0.
        (proc / "104/fd").mkdir(parents=True)
        (proc / "104/comm").write_text("worker\n")
        (proc / "104/task/104/fd").mkdir(parents=True)
        (proc / "104/task/105/fd").mkdir(parents=True)
        os.symlink("/dev/nvidia0", proc / "104/task/105/fd/4")
        _check(
            sorted(find_nvidia_dev_holders(proc))
            == [
                (102, "python3", "/dev/nvidia0"),
                (104, "worker", "/dev/nvidia0"),
            ],
            "detect worker thread holder",
        )

        # Non-symlink or unreadable fd/ fails closed instead of silently skipping.
        (proc / "103").mkdir()
        (proc / "103/fd").write_text("not-a-dir")
        try:
            find_nvidia_dev_holders(proc)
            raise AssertionError("expected unreadable fd entry to fail closed")
        except RuntimeError as exc:
            _check("Incomplete /dev/nvidia* holder scan" in str(exc), "fail closed error message")

        # Unreadable worker thread task/<tid>/fd also fails closed.
        (proc / "103/fd").unlink()
        (proc / "105/fd").mkdir(parents=True)
        (proc / "105/task/106").mkdir(parents=True)
        (proc / "105/task/106/fd").write_text("not-a-dir")
        try:
            find_nvidia_dev_holders(proc)
            raise AssertionError("expected unreadable worker fd entry to fail closed")
        except RuntimeError as exc:
            _check("Incomplete /dev/nvidia* holder scan" in str(exc), "worker fail closed error message")

    # 6. Host unload plan: dependents before the module they depend on, refcount gate, fail closed.
    with tempfile.TemporaryDirectory() as td:
        sysr = Path(td)
        (sysr / "module/nvidia").mkdir(parents=True)
        (sysr / "module/nvidia_uvm").mkdir(parents=True)
        (sysr / "module/nvidia_uvm/refcnt").write_text("0\n")
        (sysr / "module/nvidia/refcnt").write_text("3\n")
        _check(plan_host_unload(sysr) == [("nvidia_uvm", "rmmod"), ("nvidia", "refuse: refcnt=3")],
               "unload plan order and refcount gate")
        (sysr / "module/nvidia/refcnt").write_text("unreadable\n")
        _check(plan_host_unload(sysr) == [("nvidia_uvm", "rmmod"), ("nvidia", "refuse: refcnt unreadable")],
               "unreadable refcount fails closed")

    # 6b. A sysfs alias a driver makes for a name it does not own is not a loaded module, so the plan
    # records it instead of refusing on the aliasing driver's refcount.
    with tempfile.TemporaryDirectory() as td:
        sysr = Path(td)
        (sysr / "module/nvidia_rs").mkdir(parents=True)
        (sysr / "module/nvidia_rs/refcnt").write_text("1\n")
        (sysr / "module/nvidia_uvm").symlink_to("nvidia_rs")
        _check(plan_host_unload(sysr) == [("nvidia_uvm", "alias"), ("nvidia_rs", "refuse: refcnt=1")],
               "sysfs alias recorded, not unloaded")
        _check(module_present("nvidia_uvm", sysr) is False, "alias is not a loaded module")

    # 7. State-D driver task scan, default BDF, guest kernel image.
    with tempfile.TemporaryDirectory() as td:
        proc = Path(td)
        (proc / "200").mkdir()
        (proc / "200/stat").write_text("200 (bash) S 1 200 200 0 -1 0\n")
        (proc / "201").mkdir()
        (proc / "201/stat").write_text("201 (nv_open_q) D 1 201 201 0 -1 0\n")
        (proc / "202").mkdir()
        (proc / "202/stat").write_text("202 (nvidia worker) D 1 202 202 0 -1 0\n")
        _check(sorted(stuck_nvidia_processes(proc)) == [(201, "nv_open_q", "D"), (202, "nvidia worker", "D")],
               "state D driver tasks, comm with spaces")
        _check(resolve_default_bdfs({}) == ["0000:0e:00.0"], "oldbox default BDF")
        _check(resolve_default_bdfs({"NV_RS_VM_BDF": "0000:0e:00.0,0000:0e:00.1"}) ==
               ["0000:0e:00.0", "0000:0e:00.1"], "NV_RS_VM_BDF list")
        _check(resolve_kernel_image(Path(td) / "kver", {"NV_RS_VMLINUZ": "/tmp/k"}) == Path("/tmp/k"),
               "NV_RS_VMLINUZ wins")
        kbase = Path(td) / "7.3.7-gentoo"
        kbase.mkdir()
        src = Path(td) / "src"
        (src / "arch/x86/boot").mkdir(parents=True)
        (src / "arch/x86/boot/bzImage").write_text("bzImage")
        os.symlink(src, kbase / "build")
        _check(resolve_kernel_image(kbase, {}, boot_dir=Path(td) / "boot") == src / "arch/x86/boot/bzImage",
               "build-tree bzImage through the module tree's build symlink")
    print(json.dumps({"self_check": "PASS", "checks": 7}, indent=2))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Run nvidia_rs.ko or stock nvidia.ko on one or more VFIO-passed GPUs inside a disposable QEMU/KVM VM")
    ap.add_argument("--self-check", action="store_true", help="Run offline unit tests without touching any GPU")
    ap.add_argument(
        "--bdf",
        action="append",
        default=None,
        help="Host PCI BDF to pass through (may be repeated; default: NV_RS_VM_BDF or 0000:0e:00.0)",
    )
    ap.add_argument("--driver", choices=("rust", "stock"), default="rust", help="Driver to load inside the VM")
    ap.add_argument("--timeout", type=int, default=90, help="QEMU wall-clock timeout in seconds")
    ap.add_argument("--efi", action="store_true",
                    help="boot through OVMF (UEFI) instead of QEMU's direct kernel loader; the guest gets "
                         "its memory map from the UEFI memory map, so a run can differ from the loader path. "
                         "Needs the project-local OVMF copy in tmp/efi (the variable store must be writable)")
    ap.add_argument(
        "--home-mount",
        metavar="PATH",
        help="also share PATH read-only into the guest as 9p tag 'hosthome' at the same path "
        "(for large model/pack trees); off by default",
    )
    ap.add_argument(
        "--extra-blk",
        metavar="DEV[:MOUNTPOINT]",
        action="append",
        default=[],
        help="attach a raw block device read-only as virtio-blk and mount it in the guest "
        "(9p is single-threaded and far too slow for multi-GiB model loads); repeatable",
    )
    ap.add_argument("--modparams", default="", help="Extra kernel module parameters")
    ap.add_argument("--rombar-off", dest="rombar_off", action="store_true", default=True,
                    help="Pass rombar=0 to QEMU vfio-pci (on by default: reading the passed-through card's "
                    "VBIOS ROM BAR at startup stalls QEMU on the A6000, with no output at all)")
    ap.add_argument("--keep-rombar", dest="rombar_off", action="store_false",
                    help="read the device VBIOS ROM instead of forcing rombar=0")
    ap.add_argument("--romfile", default=None, help="Optional dumped VBIOS ROM file passed via romfile=<path> to QEMU vfio-pci")
    ap.add_argument("--force-unbind", action="store_true", help="Allow unbinding stock nvidia even if /dev/nvidia* holders exist")
    ap.add_argument("--no-unload", action="store_true",
                    help="Do not unload the host's driver modules before binding vfio-pci "
                         "(off by default: the harness unloads them itself, and refuses to force)")
    ap.add_argument("--dry-run", action="store_true",
                    help="Build the initramfs and print the QEMU command; touch no sysfs and start no VM")
    ap.add_argument(
        "--cmd",
        default='/repo/target/hardware-hello/cuda-parity-suite /repo/target/hardware-hello/native_hello.sm70.cubin "$GPU_BDF"',
        help="Command to execute inside the guest VM ($GPU_BDF is the first GPU BDF, $GPU_BDFS is comma-separated)",
    )
    ap.add_argument("--stop-guest", action="store_true",
                    help="stop a QEMU guest still holding --bdf with sudo kill, and run nothing else "
                         "(a guest launched through sudo survives the launcher's timeout and keeps the "
                         "IOMMU group open)")
    args = ap.parse_args()
    if args.self_check:
        return run_self_check()
    bdfs = args.bdf if args.bdf else resolve_default_bdfs()
    if args.stop_guest:
        stopped = [p for b in bdfs for p in stop_stray_guest(b)]
        print(json.dumps({"stop_guest": True, "bdfs": bdfs, "stopped_pids": stopped}, indent=2))
        return 0

    taint = int(Path("/proc/sys/kernel/tainted").read_text().strip())
    if taint & 128:
        print(f"ABORT: host kernel has oops taint bit set ({taint})")
        return 1
    stuck = stuck_nvidia_processes()
    if stuck:
        print(f"ABORT: driver tasks in state D, which cannot be killed: {stuck}")
        return 1

    tag = "-".join(b.replace(":", "_").replace(".", "_") for b in bdfs) + f"-{args.driver}" + ("-efi" if args.efi else "")
    out_dir = OUT / tag
    out_dir.mkdir(parents=True, exist_ok=True)
    initramfs_path = out_dir / "initramfs.cpio.gz"
    log_out = ROOT / f"reports/vfio-guest-{tag}.log"
    report_out = ROOT / f"reports/vfio-guest-{tag}.json"

    mount_lines = []
    extra_args = []
    block_index = 0
    if args.home_mount:
        home = os.path.abspath(args.home_mount)
        extra_args += ["-virtfs", f"local,path={home},mount_tag=hosthome,security_model=none,readonly=on"]
        qhome = shlex.quote(home)
        mount_lines += [f"mkdir -p {qhome}",
                        f"mount -t 9p -o trans=virtio,version=9p2000.L,ro,msize=1048576 hosthome {qhome}"]
    for spec in args.extra_blk:
        dev, _, mp = spec.partition(":")
        # Distinct default mountpoints: two disks both at /mnt/extra would hide each other.
        mp = mp or f"/mnt/extra{block_index}"
        qmp = shlex.quote(mp)
        extra_args += ["-drive", f"file={dev},format=raw,if=virtio,readonly=on,cache=writeback"]
        # virtio-blk enumerates in attach order as vda, vdb, ...; the guest needs the driver
        # loaded first when the host kernel builds it as a module.
        mount_lines += [f"insmod /kmods/virtio_blk.ko 2>/dev/null || true",
                        f"mkdir -p {qmp}",
                        f"mount -t ext4 -o ro,noload /dev/vd{chr(ord('a') + block_index)} {qmp}"]
        block_index += 1
    mount_block = "\n".join(mount_lines)

    host_plan = []
    if not args.dry_run:
        for bdf in bdfs:
            host_plan += ensure_vfio_bound(bdf, force_unbind=args.force_unbind, unload_modules=not args.no_unload)
    build_initramfs(args.cmd, args.modparams, args.driver, out_dir, initramfs_path, mount_block, bool(args.extra_blk))

    hole64_gb = max(64, 64 * len(bdfs))
    if args.efi:
        hole64_gb = required_efi_hole64_gb(bdfs, hole64_gb)
    ram_mb = int(os.environ.get("NV_RS_VM_RAM_MB") or max(4096, 2048 * len(bdfs)))
    qemu_cmd = build_qemu_cmd(
        bdfs,
        ram_mb=ram_mb,
        hole64_gb=hole64_gb,
        root=ROOT,
        extra_args=extra_args,
        vmlinuz=VMLINUZ,
        initramfs=initramfs_path,
        rombar_off=args.rombar_off,
        romfile=args.romfile,
        launcher=qemu_launcher(bdfs),
        firmware=efi_pflash_args(ROOT, f"OVMF_VARS-{tag}.fd") if args.efi else (),
    )

    if args.dry_run:
        print(json.dumps({"dry_run": True, "bdfs": bdfs, "driver": args.driver,
                          "initramfs": str(initramfs_path), "qemu_cmd": qemu_cmd}, indent=2))
        return 0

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

    clean_unload = check_clean_unload(out, args.driver)
    rmmod_ok = "NV_RS_VFIO_RMMOD_OK" in out
    passed = (not timed_out) and (rc == 0) and (run_rc == 0) and rmmod_ok and clean_unload and (
        suite_json is None or suite_json.get("passed") is True
    )
    # Stop the guest before the report is written, so a run that timed out does not leave the IOMMU
    # group held by an orphan QEMU and fail the next run.
    stopped = [p for b in bdfs for p in stop_stray_guest(b)]
    report = {
        "passed": passed,
        "bdf": bdfs[0] if len(bdfs) == 1 else ",".join(bdfs),
        "bdfs": bdfs,
        "driver": args.driver,
        "boot_mode": "efi" if args.efi else "loader",
        "hole64_gb": hole64_gb,
        "host_unload_plan": [list(a) for a in host_plan],
        "elapsed_ms": elapsed_ms,
        "timed_out": timed_out,
        "qemu_rc": rc,
        "guest_run_rc": run_rc,
        "rmmod_ok": rmmod_ok,
        "clean_unload": clean_unload,
        "suite_result": suite_json,
        "guests_stopped": stopped,
        "log": str(log_out),
    }
    report_out.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
