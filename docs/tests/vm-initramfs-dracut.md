# vm-initramfs-dracut

**Source:** `docs/tests/vm-initramfs-dracut.sh` (committed; runs the real `tools/vm/build_initramfs.sh`).

**Verifies:** that the build chooses its initramfs builder from the host's installkernel configuration —
`initrd_generator` read from `install.conf` with installkernel's own precedence (`$INSTALLKERNEL_CONF_ROOT`,
`/etc/kernel`, `/run/kernel`, `/usr/local/lib/kernel`, `/usr/lib/kernel`) and then the sorted drop-ins, which
can override the main file — and that each builder publishes its own content with the harness's `/init`, not the
generator's boot script. Four arms: a drop-in overriding `initrd_generator=none` selects dracut; busybox is still
the builder when the generator is not dracut; a configured dracut generator beats an installed busybox; with
neither builder the build exits 2, which `tools/validate_all.sh` reports as SKIP rather than FAIL. The staging
tree belongs to whichever builder filled it, so a build whose builder differs from the previous one rebuilds it
from scratch — that is what keeps a dracut archive from publishing busybox applets left by an earlier build.

**Run:** `sh docs/tests/vm-initramfs-dracut.sh`

**Expected:** all four arms pass and the last line is `ok`.

**Measured (2026-12-08, oldbox, kernel 7.3.7-gentoo):** `sh -n` clean. dracut is not installed here, so a
stand-in `dracut` that writes an uncompressed newc cpio is used, and a plain file stands in for busybox; the
fixture conf root is read through `INSTALLKERNEL_CONF_ROOT`. Output (`cpio`'s block counts are the build's own
extract):

```
== dracut path (drop-in overrides initrd_generator=none)
3 blocks
7571 blocks
7571 blocks
dracut args: --force --no-hostonly /home/arab/src/ai/nvdriver/target/vm/dracut.img 7.3.7-gentoo
members: 12  init first line: #!/bin/sh
== busybox wins when the generator is not dracut
7570 blocks
7570 blocks
members: 11  init first line: #!/bin/busybox sh
== a configured dracut generator beats an installed busybox
3 blocks
7571 blocks
7571 blocks
members: 12  init first line: #!/bin/sh
== no-builder path (no dracut in PATH, generator none)
exit: 2
error: no initramfs builder: installkernel's initrd_generator is none, busybox is not at
/home/arab/src/ai/nvdriver/tmp/initramfs-dracut/no-busybox (set BUSYBOX=...), and dracut is not installed
ok
```

The harness leaves its fixture archive in `target/vm/` (the build's output directory); it is not a guest-runnable
archive, so `python3 tools/vm/run_guest.py` must not be read as having run against it.

**Not established:** that a real dracut accepts `--force --no-hostonly` and produces an archive the guest can
boot — dracut is not installed on this host (`/usr/lib/dracut/dracut.conf.d` exists, no binary), so the dracut
arm is measured only against the stand-in. The two options were not checked against dracut's documentation in
this session (no network). On this host the gate reports `SKIP initramfs` with the reason above.
