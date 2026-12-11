# DRM fbdev console — both arms in the guest

Source: [drm-fbdev-console.sh](drm-fbdev-console.sh).

## What it verifies

That our module creates the framebuffer device stock creates by default, and how long the console
setup takes. Stock's `fbdev` parameter defaults to 1 (`nv_drm_fbdev_module_param = true`,
`nvidia-drm-os-interface.c:46`); ours defaults to 0, so the run passes `fbdev=1` explicitly on our arm:
this measures the path, not the default.

## Measured 2026-12-11

Arm 1 (ours, `fbdev=1`) and arm 2 (stock, default) both create `fb0` named `nvidia-drmdrmfb`, and both
switch the console to it.

Arm 1 takes 3.1 s from the fbcon takeover to the `fb0` registration; arm 2 takes 0.07 s. The difference
is the vblank wait, not the display path — arm 1's commits each wait 1 s for a vblank count change and
WARN on timeout:

```
[    4.266765] fbcon: nvidia-drmdrmfb (fb0) is primary device
[    5.333472] WARNING: drivers/gpu/drm/drm_atomic_helper.c:1927 at drm_atomic_helper_wait_for_vblanks.part.0, insmod/183
[    6.357434] WARNING: drivers/gpu/drm/drm_atomic_helper.c:1927 at drm_atomic_helper_wait_for_vblanks.part.0, insmod/183
[    7.381432] WARNING: drivers/gpu/drm/drm_vblank.c:1329 at drm_crtc_wait_one_vblank, kworker/2:1
[    8.469427] WARNING: drivers/gpu/drm/drm_atomic_helper.c:1927 at drm_atomic_helper_wait_for_vblanks.part.0, kworker/0:1
[    7.389108] nvidia_rs 0000:01:00.0: [drm] fb0: nvidia-drmdrmfb frame buffer device
```

Arm 2 logs no warning. Stock does not wait for a DRM vblank at all: its `atomic_commit` is
`nv_drm_atomic_commit` (`nvidia-drm-drv.c:155`), which applies the config, delivers the flip event, and
waits for its own flip queue (3 s), never for a vblank count. Ours uses the core helper
(`drm_atomic_helper_commit`, `nvidia_rs_drm.c:2657`), whose commit tail calls
`drm_atomic_helper_wait_for_vblanks`. Rule and the open decision:
[../DRM_COMMIT_PATH.md](../DRM_COMMIT_PATH.md).

Not established: why the vblank was not delivered in this run. Our model's vblank work does deliver in
the flip-event run ([drm-flip-event.md](drm-flip-event.md)), so the delivery path works; the cause of the
timeout here is not attributed.

The run's `passed: false` is the harness's unload check (`rmmod_ok`), not the measurement; both arms
completed with rc 0. `/proc/fb` is not present in the busybox guest, so the framebuffer is read from dmesg.
