# VFIO guest parity harness

How the 620.85.02 parity leg runs on `oldbox`: both the stock driver and `nvidia_rs` run only inside
disposable QEMU/KVM guests with the RTX A6000 passed through by `vfio-pci`. No driver is ever loaded on
the host — host module swaps hard-crashed this machine twice on 2026-12-09, so the host-side rule is:
`ensure_vfio_bound` unloads host modules *before* any unbind and refuses to unbind a driver still live on
the device; it fails closed on an unreadable or nonzero refcnt.

Card `0000:0e:00.0`, IOMMU group 34 (single device, isolated); the guest sees it as `0000:01:00.0`,
device `0x2230`. The guest boots the same kernel build the modules are keyed to (`vermagic=7.3.7-gentoo`
plus MODVERSIONS CRCs), so there is no separate guest kernel; the image comes from the build tree's
`arch/x86/boot/bzImage` because there is no readable `/boot/vmlinuz`.

`vermagic` carries only the release, not the build number, so a `.ko` built before a kernel rebuild still
looks compatible and fails at insmod on the MODVERSIONS CRCs. Both the stock arm's modules and
`nvidia_rs.ko` must be rebuilt against the running kernel before a guest run, and `target/vm/vmlinuz` must
be the refreshed `bzImage` from that build.

## Host unload plan — a name the driver only aliases

`plan_host_unload` reads `/sys/module/<name>`, and `nvidia_rs` publishes itself under the name
`nvidia_uvm` as a sysfs **link** (`kernel-open/nvidia/uvm_node.c:718-724`). A link is not a loaded module,
so the plan records it as `alias` and unloads nothing under it; the `refcnt` there is the aliasing driver's.
Measured 2026-12-11: `lsmod` and `/proc/modules` show no `nvidia_uvm` while `/sys/module/nvidia_uvm` exists
with `refcnt=1`, and the runner refused to pass the card. The DRM runs use `--no-unload`, which changes
nothing on the host and is correct because the card is already on `vfio-pci`; `nvidia_rs` itself is still
loaded (refcnt 1, held by `nvidia_rs_modeset`), so a run that tried to unload it would still refuse,
correctly. That refusal is a host-state check, never a measurement.

## Guest boot order — invariants

- The 9p shares ride on virtio, and busybox `insmod` resolves no dependencies, so `virtio_ring`, `virtio`,
  `virtio_pci_modern_dev`, `virtio_pci` must be loaded before `9pnet_virtio`. On this kernel they are
  modules (`modules.builtin` has no virtio entry), and without them the mount silently fails: the guest
  then reports the driver's tools as `not found`.
- Driver modules are staged in `/kmods` but insmod'ed **after** the 9p mounts. The stock driver reads its
  GSP firmware through the direct firmware loader, whose paths are `/lib/firmware/updates/<UTS>`,
  `/lib/firmware/updates`, `/lib/firmware/<UTS>`, `/lib/firmware`
  (`drivers/base/firmware_loader/main.c`, `fw_path[]`). In the guest root `/lib` is a symlink to
  `usr/lib`, so `/lib/firmware` only exists once the `hostusr` share is mounted at `/usr`. Loading earlier
  gives `Direct firmware load for nvidia/620.85.02/gsp_ga10x.bin failed with error -2` and
  `RmInitAdapter failed! (0x61:0x56:2114)`, and the load block's second insmod then reports
  `File exists`. `docs/tests/vm-vfio-init-order.py` holds this order.
- Stock modules installed for the running kernel are `*.ko.gz`; busybox `insmod` cannot decompress, so the
  harness stages decompressed copies.

## QEMU options — why they are what they are

- `-vga none` is required whenever a display-class device is passed through with `-display none`: QEMU
  makes the passed-through card its primary display, which leaves the guest with no console output at all.
  The run then looks like a stall — no error, no markers — rather than a failed boot.
- `rombar=0` is the default for the same reason on this card: reading the passed-through VBIOS ROM BAR at
  startup stalls QEMU with no output. `--keep-rombar` turns it back off for a run that needs the ROM.
- `-cpu host,host-phys-bits=on,host-phys-bits-limit=39` keeps the 64-bit PCI hole inside the host DMAR
  aperture; a wider window makes every BAR map fail with `VFIO_MAP_DMA ... EINVAL`.
- A `sudo`-launched QEMU survives the Python subprocess timeout (sudo execs as root), so an orphaned VM
  keeps holding `/dev/vfio/34` and the next run fails with `Device or resource busy`. The runner now stops
  any guest still holding the BDF before it writes its report (`stop_stray_guest`, matched by
  `is_guest_cmdline`), and `--stop-guest` runs just that cleanup. Measured: an orphan from a timed-out run
  produced exactly that `Device or resource busy` failure, and `--stop-guest` freed the group.
- QEMU runs unprivileged when the user can open what the guest needs (`qemu_launcher`), which also means a
  timeout kills the guest process itself instead of leaving a root-owned orphan. On `oldbox` the EDU guest
  already runs as the user (`/dev/kvm` is `root:kvm` 0660 and the user is in `kvm`), but the vfio guest
  cannot: udev grants no group for the per-group node — `50-udev-default.rules` only sets the container
  `/dev/vfio/vfio` to 0666 — so `/dev/vfio/34` measured `crw------- root root` and the runner still uses
  `sudo -n` for that path. A udev rule giving the group node to a group the user is in would make the
  vfio path unprivileged too.

## Archive format

This kernel's initramfs decompressor is LZO-only (`CONFIG_RD_LZO=y`, `CONFIG_DECOMPRESS_LZO=y`), so the
gzip archive the harness publishes fails to unpack: `Initramfs unpacking failed: decompressor failed` →
`VFS: Unable to mount root fs on unknown-block(0,0)`. The user is adding `CONFIG_RD_GZIP` and
`CONFIG_DECOMPRESS_GZIP` to `/usr/src/linux/.config`; until that build lands, a plain (uncompressed) newc
cpio built from the same staged root is the only archive this kernel unpacks.

## Boot modes

Guests boot two ways and both are gate steps: QEMU's direct `-kernel` loader, and OVMF (UEFI) through pflash.
The EFI path needs a project-local OVMF copy (`tmp/efi/`): the variable store must be writable, and the
installed files under `/usr/share/edk2/OvmfX64/` are read-only for an unprivileged run, so writing to the
shared store would change the host's firmware variables. Each run gets its own store copy, so it cannot
inherit EFI variables written by the previous run; the code half stays read-only because OVMF executes it
in place. The memory map differs between the paths, so results are recorded per path in
`docs/tests/vm-efi-guest.md`, and `run_guest.py` records `boot_mode` plus the pflash drives so an EFI
record cannot be a loader run renamed. `run_vfio_guest.py --efi` and `run_vfio_pair.py --efi` boot the
passed-through card the same way; `efi_pflash_args` lives in `tools/vm/guest_firmware.py` so both runners
share one copy rule.

## Measured (2026-12-09, oldbox, kernel 7.3.7-gentoo build #4)

Both arms run end to end in the guest with the A6000 passed through: boot, virtio + 9p modules, GSP
firmware found, insmod OK, captures written, `NV_RS_VFIO_RMMOD_OK`, clean power-off. The per-workload
numbers are in `docs/tests/vfio-pair-ab.md`. The `ours` arm needs `ga10x_gsp_rm=620`: without a profile the
module requests `nvidia/580.178.04/gsp_ga10x.bin`, which is not installed here (only `nvidia/620.85.02/`),
and the boot fails with `gsp firmware: request_firmware ... fffffffffffffffe`.

Two divergence classes measured there are environment, not model logic. The guest's PCIe topology answers
one fewer `BUS_GET_INFO` than the host capture did (both arms answer 3).

The capability nodes are not made by the driver: userspace makes them from what the driver publishes per
entry — minor, mode, and the `DeviceFileModify` flag, whose stock default is 1 (`nv-caps.c:719`). The model
now reports that flag from a real `modify_device_files` param, and NVML acts on it: an entry reporting 0
gets no node, an entry reporting 1 makes NVML `mkdir` `/dev/nvidia-caps` and `mknod` the node with the
entry's own mode, then open it and request the SMC session. NVML also compares each `/dev/nvidia*` node
against stock major 195, so the model has to publish its own major-195 node (`compat_chardev_major=1`);
a bind-mounted misc device (major 10) makes NVML try to recreate the node, and `unlink` of a mount point
fails with `EBUSY`, which is what stopped NVML from initializing. The harness no longer overlays
`/proc/driver` for the model arm, since the model publishes its own params, registry, version, gpu-prio,
`gpus/<bdf>/information` and the capability entries. Measured in
`docs/tests/caps-node-and-device-file-modify.md`.

**Not established:** that the gzip path works before the kernel is rebuilt; that the `ours` arm matches the
golden on any workload; and that the remaining open parity items (model side of `0x20801218`/`0x20801219`,
the FECS alignment, `0x20801303` heap entries 22 and 9, the BAR1 query count) are unaffected by running in
a guest rather than on the host.
