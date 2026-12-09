#!/usr/bin/env python3
"""Offline unit tests for tools/vm/run_vfio_guest.py helpers."""
from __future__ import annotations

import gzip
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/vm"))

import run_vfio_guest as vfio  # noqa: E402


class TestVfioGuestHelpers(unittest.TestCase):
    def test_resolve_and_stage_uncompressed_and_gzip_kmods(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            kbase = Path(td) / "mods"
            dst = Path(td) / "staged"
            (kbase / "kernel/fs/9p").mkdir(parents=True)
            (kbase / "kernel/fs/netfs").mkdir(parents=True)
            dst.mkdir()

            payload = b"\x7fELF-mock-kmod"
            (kbase / "kernel/fs/9p/9p.ko").write_bytes(payload)
            with gzip.open(kbase / "kernel/fs/netfs/netfs.ko.gz", "wb") as gz:
                gz.write(payload)

            p_raw = vfio.resolve_host_kmod(kbase, "kernel/fs/9p/9p.ko")
            self.assertEqual(p_raw, kbase / "kernel/fs/9p/9p.ko")
            out_raw = vfio.stage_kmod(p_raw, dst, "9p")
            self.assertEqual(out_raw.read_bytes(), payload)

            p_gz = vfio.resolve_host_kmod(kbase, "kernel/fs/netfs/netfs.ko")
            self.assertEqual(p_gz, kbase / "kernel/fs/netfs/netfs.ko.gz")
            out_gz = vfio.stage_kmod(p_gz, dst, "netfs")
            self.assertEqual(out_gz.read_bytes(), payload)

            self.assertIsNone(vfio.resolve_host_kmod(kbase, "kernel/fs/fscache/fscache.ko"))

    def test_clean_unload_supports_gsp_rm_and_gv100(self) -> None:
        # Stock driver always passes clean_unload check (unless kernel Oops/BUG/panic).
        self.assertTrue(vfio.check_clean_unload("", "stock"))
        self.assertFalse(vfio.check_clean_unload("Oops: 0000 [#1]\n", "stock"))
        # Clean Rust run without GV100 GR bring-up notes passes when RMMOD_OK is present.
        self.assertTrue(vfio.check_clean_unload("NV_RS_VFIO_RMMOD_OK", "rust"))
        self.assertFalse(vfio.check_clean_unload("", "rust"))
        # GV100 GR bring-up path requires teardown sentinel `4752001a 00000000`.
        self.assertTrue(
            vfio.check_clean_unload(
                "bringup note 47520001 00000000\n4752001a 00000000\nNV_RS_VFIO_RMMOD_OK",
                "rust",
            )
        )
        self.assertFalse(
            vfio.check_clean_unload(
                "bringup note 47520001 00000000\nNV_RS_VFIO_RMMOD_OK",
                "rust",
            )
        )
        # GA10x / GA107M GSP-RM path passes with GSP-RM up + RMMOD_OK and no errors.
        gsp_ok = "ga10x: GSP-RM up: ms after booter-load, result 42 0 0 0\nga10x: booter-unload: result, WPR2 lo, hi 0 0 0 0\nNV_RS_VFIO_RMMOD_OK\n"
        self.assertTrue(vfio.check_clean_unload(gsp_ok, "rust"))
        # GSP-RM unload error or kernel Oops fails even if RMMOD_OK appears.
        self.assertFalse(
            vfio.check_clean_unload(gsp_ok + "ga10x: unload: falcon reset failed\n", "rust")
        )
        self.assertFalse(
            vfio.check_clean_unload(
                gsp_ok + "ga10x: GSP-RM not confirmed stopped: its system memory is kept\n",
                "rust",
            )
        )
        self.assertFalse(vfio.check_clean_unload(gsp_ok + "Oops: 0000 [#1]\n", "rust"))

    def test_check_no_active_gpu_clients_blocks_held_node_and_allows_free_node(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            dev = root / "dev"
            proc = root / "proc"
            sysfs = root / "sys"
            (dev / "dri/by-path").mkdir(parents=True)
            node0 = dev / "nvidia0"
            node1 = dev / "nvidia1"
            ctl = dev / "nvidiactl"
            for n in (node0, node1, ctl):
                n.write_bytes(b"")
            card0 = dev / "dri/card0"
            card1 = dev / "dri/card1"
            for c in (card0, card1):
                c.write_bytes(b"")
            (dev / "dri/by-path/pci-0000:01:00.0-card").symlink_to(card0)
            (dev / "dri/by-path/pci-0000:02:00.0-card").symlink_to(card1)

            # Two GPUs under /proc/driver/nvidia/gpus: GPU 0 = 0000:01:00.0, GPU 1 = 0000:02:00.0.
            g0 = proc / "driver/nvidia/gpus/0000:01:00.0"
            g1 = proc / "driver/nvidia/gpus/0000:02:00.0"
            g0.mkdir(parents=True)
            g1.mkdir(parents=True)
            (g0 / "information").write_text("Model: GPU0\nDevice Minor: \t 0\n")
            (g1 / "information").write_text("Model: GPU1\nDevice Minor: \t 1\n")

            held: set[str] = set()

            def fake_fuser(cmd, **_kwargs):
                self.assertEqual(cmd[:2], ["fuser", "-v"])
                busy = [n for n in cmd[2:] if n in held]
                if busy:
                    return subprocess.CompletedProcess(cmd, 0, "1234", f"{busy[0]}: 1234")
                return subprocess.CompletedProcess(cmd, 1, "", "")

            with (
                mock.patch.object(vfio.os, "geteuid", return_value=0),
                mock.patch.object(vfio.subprocess, "run", side_effect=fake_fuser),
            ):
                # Another GPU's client holding nvidia1 + nvidiactl must NOT block idle GPU 0.
                held.update({str(node1.resolve()), str(ctl.resolve())})
                vfio.check_no_active_gpu_clients(
                    "0000:01:00.0", dev_root=dev, proc_root=proc, sys_root=sysfs
                )

                # Active holder on target GPU's nvidia0 -> RuntimeError.
                held.clear()
                held.add(str(node0.resolve()))
                with self.assertRaises(RuntimeError) as ctx:
                    vfio.check_no_active_gpu_clients(
                        "0000:01:00.0", dev_root=dev, proc_root=proc, sys_root=sysfs
                    )
                self.assertIn("refusing to unbind 0000:01:00.0", str(ctx.exception))

                # Active holder on target GPU's DRI card -> RuntimeError.
                held.clear()
                held.add(str(card0.resolve()))
                with self.assertRaises(RuntimeError):
                    vfio.check_no_active_gpu_clients(
                        "0000:01:00.0", dev_root=dev, proc_root=proc, sys_root=sysfs
                    )

                # Closed -> allowed.
                held.clear()
                vfio.check_no_active_gpu_clients(
                    "0000:01:00.0", dev_root=dev, proc_root=proc, sys_root=sysfs
                )

                # Single-GPU host: shared nvidiactl holder blocks unbind of the sole GPU.
                (g1 / "information").unlink()
                g1.rmdir()
                held.add(str(ctl.resolve()))
                with self.assertRaises(RuntimeError):
                    vfio.check_no_active_gpu_clients(
                        "0000:01:00.0", dev_root=dev, proc_root=proc, sys_root=sysfs
                    )

            # Unexpected fuser error -> fail closed.
            fake_err = subprocess.CompletedProcess(["fuser"], 2, "", "fuser failed")
            with (
                mock.patch.object(vfio.os, "geteuid", return_value=0),
                mock.patch.object(vfio.subprocess, "run", return_value=fake_err),
            ):
                with self.assertRaises(RuntimeError):
                    vfio.check_no_active_gpu_clients(
                        "0000:01:00.0", dev_root=dev, proc_root=proc, sys_root=sysfs
                    )

    def test_check_no_active_gpu_clients_requires_privileged_visibility_for_non_root(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            dev = root / "dev"
            proc = root / "proc"
            sysfs = root / "sys"
            dev.mkdir()
            (dev / "nvidia0").write_bytes(b"")
            g0 = proc / "driver/nvidia/gpus/0000:01:00.0"
            g0.mkdir(parents=True)
            (g0 / "information").write_text("Device Minor: 0\n")

            with mock.patch.object(vfio.os, "geteuid", return_value=1000):
                # sudo -n auth failure exits 1 -> must NOT be mistaken for idle GPU!
                sudo_denied = subprocess.CompletedProcess(
                    ["sudo"], 1, "", "sudo: a password is required"
                )
                with mock.patch.object(vfio.subprocess, "run", return_value=sudo_denied) as mrun:
                    with self.assertRaises(RuntimeError) as ctx:
                        vfio.check_no_active_gpu_clients(
                            "0000:01:00.0", dev_root=dev, proc_root=proc, sys_root=sysfs
                        )
                    self.assertIn("complete GPU client visibility", str(ctx.exception))
                    self.assertEqual(mrun.call_args.args[0][:2], ["sudo", "-n"])

                # Privileged fuser finds active holder -> exit 0 -> RuntimeError.
                sudo_busy = subprocess.CompletedProcess(["sudo"], 0, "1234", "nvidia0: 1234")
                with mock.patch.object(vfio.subprocess, "run", return_value=sudo_busy):
                    with self.assertRaises(RuntimeError) as ctx:
                        vfio.check_no_active_gpu_clients(
                            "0000:01:00.0", dev_root=dev, proc_root=proc, sys_root=sysfs
                        )
                    self.assertIn("refusing to unbind", str(ctx.exception))

                # Privileged fuser confirms zero holders -> sentinel exit 42 -> allowed.
                sudo_idle = subprocess.CompletedProcess(["sudo"], 42, "", "")
                with mock.patch.object(vfio.subprocess, "run", return_value=sudo_idle):
                    vfio.check_no_active_gpu_clients(
                        "0000:01:00.0", dev_root=dev, proc_root=proc, sys_root=sysfs
                    )


class BoundDriverTests(unittest.TestCase):
    """`ensure_vfio_bind` must cope with a host that has never loaded vfio-pci.

    The driver directory it writes to is created by the module load, so on a fresh host the
    bind fails with a bare traceback unless the module is loaded first. The lookup is also
    used to decide that an EBUSY from the explicit bind is success (driver_override can make
    the driver core bind the device on its own).
    """

    def test_unbound_device_has_no_driver(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "bus/pci/devices/0000:01:00.0").mkdir(parents=True)
            self.assertIsNone(vfio.bound_driver("0000:01:00.0", sys_root=root))

    def test_bound_device_reports_the_driver_name(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            dev = root / "bus/pci/devices/0000:01:00.0"
            dev.mkdir(parents=True)
            (root / "bus/pci/drivers/vfio-pci").mkdir(parents=True)
            (dev / "driver").symlink_to(root / "bus/pci/drivers/vfio-pci")
            self.assertEqual(vfio.bound_driver("0000:01:00.0", sys_root=root), "vfio-pci")


class GuestCpuTests(unittest.TestCase):
    """The guest must clamp its physical address width to the host IOMMU aperture.

    With `host-phys-bits=on` alone, q35 places the GPU's 64-bit BARs far above the window a
    39-bit DMAR advertises and every BAR map fails with `VFIO_MAP_DMA ... EINVAL`.
    """

    def test_default_clamps_phys_bits_to_iommu_width(self) -> None:
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("NV_RS_VM_CPU", None)
            self.assertEqual(
                vfio.guest_cpu(), "host,host-phys-bits=on,host-phys-bits-limit=39"
            )

    def test_phys_bits_alone_is_not_the_default(self) -> None:
        # phys-bits=39 only warns about the mismatch; it does not move the 64-bit hole.
        self.assertNotEqual(vfio.DEFAULT_GUEST_CPU, "host,phys-bits=39")

    def test_env_override_is_honoured(self) -> None:
        with mock.patch.dict(os.environ, {"NV_RS_VM_CPU": "host,phys-bits=39"}, clear=False):
            self.assertEqual(vfio.guest_cpu(), "host,phys-bits=39")

    def test_eight_gpu_window_expands_phys_bits_limit(self) -> None:
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("NV_RS_VM_CPU", None)
            # 8 GPUs: 16 GiB RAM + 512 GiB 64-bit PCI hole cannot fit in 39 bits (512 GiB).
            self.assertEqual(
                vfio.guest_cpu(ram_mb=16384, hole64_gb=512),
                "host,host-phys-bits=on,host-phys-bits-limit=40",
            )


class BuildQemuCmdTests(unittest.TestCase):
    """QEMU argument assembly is pure, so its shape can be asserted without a GPU."""

    def setUp(self) -> None:
        patcher = mock.patch.dict(os.environ, {}, clear=False)
        patcher.start()
        self.addCleanup(patcher.stop)
        os.environ.pop("NV_RS_VM_CPU", None)

    def _cmd(self, bdfs: list[str], **overrides) -> list[str]:
        kwargs = dict(
            ram_mb=4096,
            hole64_gb=64,
            root=Path("/repo"),
            extra_args=[],
            vmlinuz=Path("/repo/target/vm/vmlinuz"),
            initramfs=Path("/repo/target/vm-vfio/initramfs.cpio.gz"),
        )
        kwargs.update(overrides)
        return vfio.build_qemu_cmd(bdfs, **kwargs)

    def test_cpu_is_the_iommu_clamped_model(self) -> None:
        cmd = self._cmd(["0000:01:00.0"])
        cpu = cmd[cmd.index("-cpu") + 1]
        self.assertEqual(cpu, vfio.DEFAULT_GUEST_CPU)
        self.assertIn("host-phys-bits-limit=39", cpu)

    def test_explicit_cpu_wins(self) -> None:
        cmd = self._cmd(["0000:01:00.0"], cpu="host,host-phys-bits=on")
        self.assertEqual(cmd[cmd.index("-cpu") + 1], "host,host-phys-bits=on")

    def test_firmware_drives_are_recorded_only_for_an_efi_run(self) -> None:
        self.assertFalse([a for a in self._cmd(["0000:01:00.0"]) if a.startswith("if=pflash")])
        cmd = self._cmd(["0000:01:00.0"], firmware=[
            "-drive", "if=pflash,format=raw,readonly=on,file=/repo/tmp/efi/OVMF_CODE.fd",
            "-drive", "if=pflash,format=raw,file=/repo/tmp/efi/OVMF_VARS-efi.fd",
        ])
        pflash = [a for a in cmd if a.startswith("if=pflash")]
        self.assertEqual(len(pflash), 2, "the code half and the writable variable store")

    def test_command_uses_the_launcher_prefix(self) -> None:
        cmd = self._cmd(["0000:01:00.0"], launcher=["sudo", "-n", "qemu-system-x86_64"])
        self.assertEqual(cmd[:3], ["sudo", "-n", "qemu-system-x86_64"])
        cmd = self._cmd(["0000:01:00.0"])
        self.assertEqual(cmd[0], "qemu-system-x86_64",
                         "unprivileged by default, so a timeout kills the guest process itself")

    def test_single_gpu_gets_root_port_without_pcie_switch(self) -> None:
        cmd = self._cmd(["0000:01:00.0"])
        # The device argument carries rombar=0, so match the device rather than an exact element.
        self.assertTrue([a for a in cmd if a.startswith("vfio-pci,host=0000:01:00.0,bus=rp0")])
        self.assertNotIn("x3130-upstream", " ".join(cmd))

    def test_multi_gpu_gets_common_pcie_switch(self) -> None:
        cmd = self._cmd(["0000:b2:00.0", "0000:b3:00.0"], hole64_gb=128)
        joined = " ".join(cmd)
        self.assertIn("x3130-upstream,id=sw_up,bus=rp0", joined)
        self.assertIn("vfio-pci,host=0000:b2:00.0,bus=sw_dn0", joined)
        self.assertIn("vfio-pci,host=0000:b3:00.0,bus=sw_dn1", joined)
        self.assertIn("q35-pcihost.pci-hole64-size=128G", joined)

    def test_vfio_device_needs_the_emulated_vga_removed(self) -> None:
        # With -display none QEMU makes a passed-through display-class device the primary display,
        # which leaves the guest with no console output at all: the run looks like a stall, with no
        # error and no markers. Without a passed-through device the emulated VGA is harmless.
        joined = " ".join(self._cmd(["0000:01:00.0"]))
        self.assertIn("-vga none", joined)
        self.assertLess(joined.index("-display none"), joined.index("-vga none"))
        self.assertNotIn("-vga none", " ".join(self._cmd([])))

    def test_boot_artifacts_and_mounts_are_wired(self) -> None:
        joined = " ".join(self._cmd(["0000:01:00.0"]))
        self.assertIn("-kernel /repo/target/vm/vmlinuz", joined)
        self.assertIn("-initrd /repo/target/vm-vfio/initramfs.cpio.gz", joined)
        self.assertIn("console=ttyS0 rdinit=/init panic=-1 nokaslr pci=realloc", joined)
        self.assertIn("local,path=/repo,mount_tag=repo", joined)
        self.assertIn("local,path=/usr,mount_tag=hostusr", joined)

    def test_rombar_is_off_by_default(self) -> None:
        # QEMU reads a passed-through card's VBIOS ROM at startup; on the A6000 that leaves the run
        # with no console output at all, so rombar=0 is the default and --keep-rombar turns it back on.
        joined = " ".join(self._cmd(["0000:01:00.0"]))
        self.assertIn("vfio-pci,host=0000:01:00.0,bus=rp0,rombar=0", joined)
        self.assertNotIn("rombar", " ".join(self._cmd(["0000:01:00.0"], rombar_off=False)))

    def test_extra_args_are_appended_before_kernel(self) -> None:
        cmd = self._cmd(
            ["0000:01:00.0"], extra_args=["-drive", "file=/dev/x,format=raw,if=virtio"]
        )
        self.assertLess(cmd.index("-drive"), cmd.index("-kernel"))


class StockLoadBlockTests(unittest.TestCase):
    def test_drm_insmod_is_best_effort(self) -> None:
        line = vfio.stock_drm_preload_line("6.8.12-30-pve")
        self.assertTrue(line.startswith("insmod "))
        self.assertIn("/usr/lib/modules/6.8.12-30-pve/kernel/drivers/gpu/drm/drm.ko", line)
        self.assertIn("2>/dev/null || true", line)
        # A hard `insmod ... &&` chain aborts the arm where CONFIG_DRM is built in (PVE).
        self.assertNotIn("&&", line)


class StageBusyboxTests(unittest.TestCase):
    """A dynamically linked busybox must bring its interpreter and libraries.

    Debian's /usr/bin/busybox is dynamic; without its ELF interpreter the guest kernel
    panics with "Failed to execute /init (error -2)" before any driver code runs. The shell
    path is covered by test_initramfs_build.py; this covers the Python harness.
    """

    def setUp(self) -> None:
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.fs = Path(workspace.name) / "root"
        (self.fs / "usr/lib").mkdir(parents=True)
        (self.fs / "etc").mkdir()
        # Mirror build_initramfs(): lib/lib64/sbin are symlinks into usr/.
        (self.fs / "lib").symlink_to("usr/lib")
        (self.fs / "lib64").symlink_to("usr/lib64")
        (self.fs / "sbin").symlink_to("usr/sbin")

    def _staged_libs(self) -> list[str]:
        return [p.name for p in (self.fs / "usr").rglob("*") if p.is_file()]

    def test_dynamic_binary_stages_elf_interpreter_and_libraries(self) -> None:
        src = Path(self.fs.parent) / "fake-busybox"
        shutil.copy2(sys.executable, src)

        vfio.stage_busybox(self.fs, src=src)

        self.assertTrue((self.fs / "bin" / "busybox").is_file())
        staged = self._staged_libs()
        self.assertTrue(
            any(name.startswith("ld-linux") for name in staged),
            f"ELF interpreter was not staged: {staged}",
        )
        self.assertIn("libc.so.6", staged)

    def test_staging_works_through_the_lib_symlinks(self) -> None:
        # fs/lib is a symlink into usr/lib; creating the parent through it used to raise
        # FileExistsError and abort the build.
        src = Path(self.fs.parent) / "fake-busybox"
        shutil.copy2(sys.executable, src)

        vfio.stage_busybox(self.fs, src=src)

        self.assertTrue((self.fs / "lib").is_symlink())
        self.assertTrue((self.fs / "usr" / "lib").is_dir())

    def test_non_elf_source_copies_only_busybox(self) -> None:
        src = Path(self.fs.parent) / "shellscript"
        src.write_text("#!/bin/sh\necho hi\n")
        src.chmod(0o755)

        vfio.stage_busybox(self.fs, src=src)

        self.assertTrue((self.fs / "bin" / "busybox").is_file())
        self.assertEqual(self._staged_libs(), [])

    def test_static_busybox_detected_under_non_english_locale(self) -> None:
        # Localised ldd (de_DE) exits 1 with a translated message for static binaries; the
        # C-locale override must make it report the English text the check matches.
        src = Path(self.fs.parent) / "fake-busybox"
        shutil.copy2(sys.executable, src)

        def fake_run(cmd, **kwargs):
            env = kwargs.get("env") or {}
            if env.get("LC_ALL") == "C":
                return subprocess.CompletedProcess(cmd, 1, "", "\tnot a dynamic executable\n")
            return subprocess.CompletedProcess(
                cmd, 1, "", "\tDas Programm ist nicht dynamisch gelinkt\n"
            )

        with mock.patch.dict(vfio.os.environ, {"LC_ALL": "de_DE.UTF-8", "LANG": "de_DE.UTF-8"}):
            with mock.patch.object(vfio.subprocess, "run", side_effect=fake_run):
                vfio.stage_busybox(self.fs, src=src)

        self.assertTrue((self.fs / "bin" / "busybox").is_file())
        self.assertEqual(self._staged_libs(), [])

    def test_ldd_failure_raises_instead_of_silently_staging_only_busybox(self) -> None:
        src = Path(self.fs.parent) / "fake-busybox"
        shutil.copy2(sys.executable, src)

        with mock.patch.object(
            vfio.subprocess,
            "run",
            side_effect=subprocess.TimeoutExpired(["ldd", str(src)], 30),
        ):
            with self.assertRaises(RuntimeError) as ctx:
                vfio.stage_busybox(self.fs, src=src)
            self.assertIn("failed to inspect busybox dependencies", str(ctx.exception))

        failed = subprocess.CompletedProcess(["ldd", str(src)], 2, "", "ldd: internal error")
        with mock.patch.object(vfio.subprocess, "run", return_value=failed):
            with self.assertRaises(RuntimeError) as ctx:
                vfio.stage_busybox(self.fs, src=src)
            self.assertIn("ldd failed while inspecting busybox", str(ctx.exception))


    def test_qemu_launcher_is_unprivileged_only_when_kvm_and_the_group_node_are_openable(self) -> None:
        tree = Path(tempfile.mkdtemp(prefix="vfio-node-"))
        try:
            group = tree / "34"          # the group dir is named by its number, not by the link name
            group.mkdir()
            dev = tree / "bus/pci/devices/0000:0e:00.0"
            dev.mkdir(parents=True)
            (dev / "iommu_group").symlink_to(group)
            vfio_root = tree / "vfio"
            vfio_root.mkdir()
            node = vfio_root / group.name
            node.write_text("")
            kvm = tree / "kvm"
            kvm.write_text("")

            def deny(*paths: Path):
                def access(path, mode):
                    return Path(path) not in paths
                return access

            with mock.patch.object(vfio.os, "access", side_effect=deny()):
                self.assertEqual(vfio.qemu_launcher(["0000:0e:00.0"], kvm, tree, vfio_root),
                                 ["qemu-system-x86_64"])
            with mock.patch.object(vfio.os, "access", side_effect=deny(node)):
                self.assertEqual(vfio.qemu_launcher(["0000:0e:00.0"], kvm, tree, vfio_root),
                                 ["sudo", "-n", "qemu-system-x86_64"],
                                 "the group node is 0600 root:root, so a passed-through guest needs root")
            with mock.patch.object(vfio.os, "access", side_effect=deny(kvm)):
                self.assertEqual(vfio.qemu_launcher(["0000:0e:00.0"], kvm, tree, vfio_root),
                                 ["sudo", "-n", "qemu-system-x86_64"], "no KVM access needs root")
            self.assertEqual(vfio.qemu_launcher(["0000:0e:00.0"], kvm, tree / "missing", vfio_root),
                             ["sudo", "-n", "qemu-system-x86_64"], "an absent group node needs root")
        finally:
            shutil.rmtree(tree)

    def test_efi_hole64_covers_the_card_64bit_bars(self) -> None:
        tree = Path(tempfile.mkdtemp(prefix="vfio-bars-"))
        try:
            dev = tree / "bus/pci/devices/0000:0e:00.0"
            dev.mkdir(parents=True)
            # The A6000 as the host sized it: BAR0 16 MiB (not 64-bit), BAR1 64 GiB, BAR3 32 MiB.
            rows = [
                (0x00000000, 0x00ffffff, 0x40200),
                (0x1000000000, 0x1fffffffff, 0x14220c),
                (0, 0, 0),
                (0x2000000000, 0x2001ffffff, 0x14220c),
            ]
            (dev / "resource").write_text("\n".join(
                f"{s:#018x} {e:#018x} {f:#018x}" for s, e, f in rows) + "\n")
            self.assertEqual(vfio.bar_sizes_mib("0000:0e:00.0", tree),
                             [(16, 0x40200), (65536, 0x14220c), (0, 0), (32, 0x14220c)])
            self.assertEqual(vfio.required_efi_hole64_gb(["0000:0e:00.0"], 64, tree), 129,
                             "64 GiB + 32 MiB plus one alignment gap, and not QEMU's default 64G")
            self.assertEqual(vfio.required_efi_hole64_gb(["0000:0e:00.0"], 256, tree), 256,
                             "a window already large enough for the BAR sum plus the alignment gap is left alone")
            self.assertEqual(vfio.required_efi_hole64_gb(["0000:0e:00.1"], 64, tree), 64,
                             "a card with no readable resource file keeps the requested window")
        finally:
            shutil.rmtree(tree)

    def test_stop_stray_guest_matches_only_the_guest_and_kills_with_sudo(self) -> None:
        proc = Path(tempfile.mkdtemp(prefix="vfio-proc-"))
        try:
            for pid, cmdline in ((53639, b"qemu-system-x86_64\x00-device\x00vfio-pci,host=0000:0e:00.0,bus=rp0\x00"),
                                 (53700, b"grep\x000000:0e:00.0\x00")):
                d = proc / str(pid)
                d.mkdir()
                (d / "cmdline").write_bytes(cmdline)
            self.assertTrue(vfio.is_guest_cmdline(
                ["qemu-system-x86_64", "-device", "vfio-pci,host=0000:0e:00.0"], "0000:0e:00.0"))
            self.assertFalse(vfio.is_guest_cmdline(["grep", "0000:0e:00.0"], "0000:0e:00.0"))
            self.assertEqual(vfio.stray_guest_pids("0000:0e:00.0", proc), [53639])

            calls: list[list[str]] = []
            def fake_kill(cmd, **kwargs):
                calls.append(cmd)
                return subprocess.CompletedProcess(cmd, 0, "", "")

            self.assertEqual(vfio.stop_stray_guest("0000:0e:00.0", proc, kill=fake_kill), [53639])
            self.assertEqual(calls, [["sudo", "-n", "kill", "53639"]])
            self.assertEqual(vfio.stop_stray_guest("0000:0e:00.1", proc, kill=fake_kill), [])
            self.assertEqual(len(calls), 1, "nothing is killed when no guest holds the BDF")
        finally:
            shutil.rmtree(proc)


if __name__ == "__main__":
    unittest.main()
