# DRM composition path — arm 1 run in the guest

Source: [drm-composition-path.sh](drm-composition-path.sh) (the run),
[drm-composition-probe.c](drm-composition-probe.c) (the probe).

## What it verifies

That a commit carrying a blend-mode value reaches the driver's atomic check and the flush path on
both composition paths: the window path (primary plane, crtc enabled through the legacy `SETCRTC`
ioctl) and the cursor path (atomic commit with the `pixel blend mode` property). The probe stages
`premultiplied` and `additive` and each single-property `TEST_ONLY` commit, so it also shows the
cursor plane's property instances are attached, as in
[drm-plane-probe.c](drm-plane-probe.c).

The composition method values themselves are pushed into the pushbuffer and consumed by the GPU, so
they are not readable from user space or from inside the guest. This test can only show that the path
runs without error; the encoding is pinned offline by
[drm-composition-encoding.py](drm-composition-encoding.py).

Expected from the source: `SETCRTC` ok (window pushed with the primary layer's default composition,
`OPAQUE` at depth 8), then the cursor commit accepted for both alpha entries, and
`nv_rs_crtc_atomic_flush` running without error.

## Measured 2026-12-11 — the probe did not run: the model never bound the card in the guest

The probe compiles clean on the host (`gcc -static -Wall -D__user= -I/usr/src/linux/include/uapi`).
The guest run stops before the DRM path:

```
insmod: can't insert '/repo/kernel-open/nvidia_rs_drm.ko': Invalid argument
ARM_OURS_COMPOSITION_PATH:
open: No such file or directory
```

`nv_rs_setup_kms_objects` returns `-EINVAL` because `caps.layer_formats` and `caps.cursor_formats` are
empty, and they are empty because the GPU was never acquired: the model's PCI probe returns before it
prints anything. The probe reads BAR0 offsets 0, 4 and `0xa00` for `boot0`/`boot1`/`boot42`, and in the
guest no BAR read works at all:

```
hexdump -C -n 8 /sys/bus/pci/devices/0000:01:00.0/resource0
hexdump: /sys/bus/pci/devices/0000:01:00.0/resource0: Input/output error
hexdump: /sys/bus/pci/devices/0000:01:00.0/resource1: Input/output error
readlink /sys/bus/pci/devices/0000:01:00.0/driver      -> empty
```

Config space still reads in the guest, and it answers inconsistently:

```
vendor=0x10de device=0x2230 class=0x030000 rev=a1
header type at 0x0c = 0x10          (the run that measured arm 1 scanned it as type 00)
subsystem ids at 0x2c = 00 00 00 00 (the host reports subsystem 1459 through lspci, and 0 through
                                     od and setpci at the same moment)
```

The stock arm says the same thing about the same card in the same guest, so this is the
card's state and not the model:

```
NVRM: The NVIDIA GPU 0000:01:00.0 (PCI ID: 10de:2230) installed in this system has
NVRM: fallen off the bus and is not responding to commands.
nvidia 0000:01:00.0: probe with driver nvidia failed with error -1
```

Host health at the same time: `tainted` 4160 (no oops bit), no `D`-state driver task, no `nvidia_rs`
module loaded, PCIe link up (2.5 GT/s x8, downgraded from x16), no AER errors, PM runtime status
`active`. Arm 1 measured normally earlier the same day with this same card and this same run script
(8 planes, 42 properties, the warning on the 4 primary planes only), so the change is in the card's
state, not in the test. GPU guest work was stopped and reported to the user; nothing on the host was
reset — recovery is the user's decision.

**Status: blocked, result not measured.** Re-run with `sh docs/tests/drm-composition-path.sh` once the
card answers BAR0 reads again.

Log: `reports/vfio-guest-0000_0e_00_0-rust.log` (overwritten by each run; the last runs hold the failed
insmod, not a measurement).
