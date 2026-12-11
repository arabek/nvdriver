# DRM fbdev console — both arms in the guest

Source: [drm-fbdev-console.sh](drm-fbdev-console.sh).

## What it verifies

That our module creates the framebuffer device stock creates by default, and how long the console setup
takes. Stock's `fbdev` parameter defaults to 1 (`nv_drm_fbdev_module_param = true`,
`nvidia-drm-os-interface.c:46`); ours now defaults to 1 as well, so neither arm passes the parameter and
the run measures the default.

## Measured 2026-12-11 — after the commit-path and default change

Both arms create `fb0` named `nvidia-drmdrmfb` and switch the console to it, with no WARN.

Arm 1 takes 5.4 ms from the fbcon takeover to the `fb0` registration; arm 2 takes 72 ms. Before the
change arm 1 took 3.1 s, because each of its commits waited 1 s for a vblank count change and WARNed on
timeout (`drm_atomic_helper.c:1927`, four WARNs). Stock has no such wait; neither has ours now —
[../DRM_COMMIT_PATH.md](../DRM_COMMIT_PATH.md).

```
arm 1: [ 4.261505] fbcon: nvidia-drmdrmfb (fb0) is primary device
       [ 4.266857] nvidia_rs 0000:01:00.0: [drm] fb0: nvidia-drmdrmfb frame buffer device
arm 2: [ 3.859105] fbcon: nvidia-drmdrmfb (fb0) is primary device
       [ 3.931647] nvidia 0000:01:00.0: [drm] fb0: nvidia-drmdrmfb frame buffer device
```

Arm 1's registration line reports `fbdev=1` with no parameter passed, which is the new default.

## Regression pass 2026-12-11

Unchanged: both arms create `fb0` (`nvidia-drmdrmfb`) with no WARN. Arm 1 takes 5.3 ms from the fbcon
takeover (4.264887) to the `fb0` line (4.270202); arm 2 takes 72 ms (3.903611 → 3.975964).

The run's `passed: false` is the harness's unload check (`rmmod_ok`), not the measurement; both arms
completed with rc 0. `/proc/fb` is not present in the busybox guest, so the framebuffer is read from dmesg.
