# DRM vblank cadence — both arms in the guest

Source: [drm-vblank-cadence.sh](drm-vblank-cadence.sh), [drm-vblank-cadence.c](drm-vblank-cadence.c).

## What it verifies

That the model's own vblank source advances the DRM vblank count, and at what cadence, measured from user
space. `DRM_IOCTL_WAIT_VBLANK` with `_DRM_VBLANK_RELATIVE` blocks until the count changes, so each call's
duration is the delivery cadence and the reply's `sequence` is the count. This measures the source itself,
not a commit path.

It needs the `vblank` module parameter on: with it off there is no vblank source (stock's rule,
`nvidia-drm-crtc.c:2650`), `drm_vblank_init` is not called, so `drm_dev_has_vblank(dev)` is false and the
ioctl answers `EOPNOTSUPP`.

Build on the host with the uapi headers (`gcc -static -D__user= -I/usr/src/linux/include/uapi`), run in the
guest from the 9p share.

## Measured 2026-12-11

Arm 1 (ours, `vblank=1`): 20 calls, all ok, each 16–17 ms, sequence 3 → 22.
Arm 2 (stock, `vblank=1`): 20 calls, all ok, each 16–17 ms, sequence 4 → 23, no WARN.

The cadence is the mode frame time: the guest mode is 640x480, and `kms_vblank_delay_jiffies` gives 16 ms
for that mode. Both arms deliver at that cadence, so the model's source is not the problem.

The arm-1 run that produced these numbers also carried the insmod-time console wait timeout (WARN at
`drm_crtc_wait_one_vblank`, `drm_vblank.c:1329`, workqueue `events`, work `drm_fb_helper_damage_work`). In
that run the count was 2 before the first probe call and the wait during insmod timed out, i.e. no vblank
reached the core during the console wait while deliveries ran normally once the device was registered. That
combination is what established the cause — the device is not on `nv_rs_drm_devices` yet when the fbdev
setup runs, and our vblank callback resolves the device from that list; stock's callback gets the crtc from
the KMS callback argument, so it does not depend on the list. Details in
[../DRM_COMMIT_PATH.md](../DRM_COMMIT_PATH.md).

## Reproduction counts for the insmod-time timeout

Arm 1, same command repeated: 1 of 6, then 2 of 14, then 3 of 8 (all inside the insmod window). Arm 2
(stock, `vblank=1`): 0 WARN in the runs made. Control run — console output only after registration
completes, so the device is already on the list — produced no WARN from those outputs; the WARNs it did
show were the insmod-window ones.

## Blocked

Nothing here is blocked. The fix is a lookup-path choice, put to the user: see
[../DRM_COMMIT_PATH.md](../DRM_COMMIT_PATH.md).
