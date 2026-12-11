# vm-vfio-init-order

**Source:** `docs/tests/vm-vfio-init-order.py` (committed; runs the real `tools/vm/run_vfio_guest.py`
`build_initramfs` with the host reads stubbed — no kernel build tree, busybox or QEMU).

**Verifies:** the guest `/init` load order. Driver modules must be staged but must not appear in the
pre-mount insmod block, because `/lib` is a symlink to `usr/lib` and `/lib/firmware` only exists after the
`hostusr` 9p share is mounted at `/usr`; the load block must insmod `nvidia.ko` after that mount. It also
checks the virtio chain is in the pre-mount block (busybox `insmod` resolves no dependencies, so
`9pnet_virtio` needs `virtio_ring`/`virtio`/`virtio_pci` first), that the driver modules are still staged in
`/kmods`, that `/lib` resolves to `usr/lib`, and that the Rust arm's `/init` loads `nvidia_rs.ko` and loads
no stock driver module.

**Run:** `python3 docs/tests/vm-vfio-init-order.py`

**Expected:** all checks pass and the last line is `ok`.

**Measured (2026-12-09, oldbox):**

```
== stock arm, insmod lines before the hostusr mount
   insmod /kmods/virtio_ring.ko
   insmod /kmods/virtio.ko
   insmod /kmods/virtio_pci_modern_dev.ko
   insmod /kmods/virtio_pci.ko
   insmod /kmods/netfs.ko
   insmod /kmods/9pnet.ko
   insmod /kmods/9pnet_virtio.ko
   insmod /kmods/9p.ko
   insmod /kmods/ecc.ko
== stock arm, first driver insmod after the mount
   insmod "$STOCK_DIR/nvidia.ko"  && \
staged kmods: 9p.ko 9pnet.ko 9pnet_virtio.ko ecc.ko netfs.ko nvidia-uvm.ko nvidia.ko virtio.ko virtio_pci.ko virtio_pci_modern_dev.ko virtio_ring.ko
/lib -> /tmp/tmp1pl2jbga/out/root/usr/lib
ok
```

Before the fix the pre-mount block contained `insmod /kmods/nvidia.ko` and `insmod /kmods/nvidia-uvm.ko`
and the guest failed with `Direct firmware load for nvidia/620.85.02/gsp_ga10x.bin failed with error -2`,
`RmInitAdapter failed! (0x61:0x56:2114)`, then `insmod: can't insert '/kmods/nvidia.ko': File exists`.

The QEMU display/ROM assertions, the guest-stop assertions and the launcher assertions live in
`tests/vm/test_vfio_guest_helpers.py` (`-vga none` present when a device is passed through and absent when
none is; `rombar=0` by default and absent with `rombar_off=False`; `is_guest_cmdline` matches only the QEMU
process, not another process that mentions the BDF; `stop_stray_guest` calls `sudo -n kill` on the matched
pids only; `qemu_launcher` returns plain QEMU when KVM and the vfio group node are both openable and
`sudo -n` when either is not; the unload plan records a driver-created `/sys/module` alias as `alias` instead of refusing on the
aliasing driver's refcount, and `module_present` does not count an alias as a loaded module):
`python3 tests/vm/test_vfio_guest_helpers.py` → `Ran 29 tests ... OK` (2026-12-11).

**Not established:** that a guest boots from the archive this produces — the test only inspects the
generated `/init` and the staging tree, it does not run QEMU.
