# DRM commit path — our commit mirrors stock's shape

Read before changing `mode_config.funcs.atomic_commit`, before answering a vblank question, or before
changing the fbdev module-parameter default.

## Stock's commit shape, and ours

Stock registers `nv_drm_atomic_commit` as `drm_mode_config_funcs.atomic_commit`
(`nvidia-drm-drv.c:155`). Its shape: `drm_atomic_helper_swap_state` (stall = false), update the legacy
state, apply the modeset config (the flip itself, synchronous through nvkms), deliver the flip event,
then wait for its own flip queue to drain — `wait_event_timeout(nv_dev->flip_event_wq,
list_empty(&nv_crtc->flip_list), 3 * HZ)` (`nvidia-drm-modeset.c:917-924`). It never waits for a DRM
vblank count to change, and it uses none of the core helper's commit-object bookkeeping.

Ours now registers its own hook, `nv_rs_atomic_commit` (`nvidia_rs_drm.c`), implementing the same shape.
The flip and the event are done by the plane and crtc helper callbacks, which `commit_planes` runs. Kept:
`prepare_planes` (it is what runs our plane `prepare_fb` hook, which attaches the dma-fence for explicit
sync; stock has no plane prepare hook), `update_legacy_modeset_state`, `wait_for_fences` (stock has no
fence wait; the result is not used, as in the core helper, because stock's commit must not fail after the
swap), and the three commit steps in stock's order: modeset disables, planes (flags 0), modeset enables.
Dropped: the vblank wait, and the commit-object bookkeeping (`setup_commit`, `commit_hw_done`,
`commit_cleanup_done`) — stock has no equivalent, its flip queue replaces it. Calling
`commit_cleanup_done` without `setup_commit` WARNs, because `setup_commit` is what allocates the commit
object those calls read (`drm_atomic_helper.c:2789`).

The state reference belongs to the caller (the atomic ioctl puts it after we return), so the hook must not
put it. Stock commits synchronously in both modes, so ours does too; `nonblock` is not used.

## Event delivery

Stock sends the flip event at the point the flip completes when the `vblank` module parameter is off,
which is its default (`nvidia-drm-os-interface.c:47`, `nvidia-drm-modeset.c:888-895`); it arms the event
on the core vblank only when the parameter is on. Ours follows the same rule in `nv_rs_crtc_atomic_flush`.

## Vblank parameter

`vblank` defaults to false, as stock's does. With it off there is no vblank source: `enable_vblank`
returns `-ENODEV` (stock's rule, `nvidia-drm-crtc.c:2650`), `disable_vblank` returns at once,
`drm_crtc_vblank_on`/`off` are not called (stock gates both, `nvidia-drm-modeset.c:455`, `:530`), and
`drm_vblank_init` is not called for a kernel where `struct drm_crtc_state` has no vblank field
(`nvidia-drm-drv.c:1003-1013`, `NV_DRM_CRTC_STATE_HAS_NO_VBLANK`), so `dev->num_crtcs` stays 0 and
nothing may read the vblank arrays; `drm_crtc_send_vblank_event` is safe because it checks
`drm_dev_has_vblank(dev)`. With the parameter on, the model's own vblank source runs: `kms_enable_vblank`
queues a per-head delayed work at the mode rate (`kms_vblank_delay_jiffies`), and the work calls the DRM
callback each pass while enabled (`kms_vblank_work_fn`), which runs `drm_crtc_handle_vblank`. For a
physical card the work also tracks real hardware vblank IRQs (`hw_vblank_seq`,
`kms_vblank_irq_trampoline`) and backs off the synthetic cadence while they keep arriving.

## fbdev default

Stock's `fbdev` parameter defaults to 1 (`nvidia-drm-os-interface.c:46); its own description says
"default (1)"); ours now defaults to 1 as well. With the console path the arms produce the same `fb0`
(`nvidia-drmdrmfb`) — measured in [tests/drm-fbdev-console.md](tests/drm-fbdev-console.md).

## Measured 2026-12-11 (after the change)

Commit duration and event delivery, both arms: [tests/drm-flip-event.md](tests/drm-flip-event.md). Our arm
returns from an event commit in 0 ms and delivers `DRM_EVENT_FLIP_COMPLETE`; stock in 14 ms / 0 ms. No
WARN on either arm. With `vblank=1` on our arm the event is armed on the core vblank and still delivered;
the console-output path (`drm_fb_helper_fb_dirty`, `drm_fb_helper.c:327`) then waits one vblank per
output, which timed out once with a WARN and succeeded in three later runs of the same command. The cause is
established below. Stock with `vblank=1` logged no WARN.

## Vblank delivery during the fbdev setup window — cause established 2026-12-11

`nv_rs_drm_cb_vblank` resolves the DRM device from `nv_rs_drm_devices` by `gpu_id`, and
`nv_rs_drm_register_gpu` adds the device to that list after `nv_rs_drm_setup_fbdev()`
(`nvidia_rs_drm.c:3527`, after `:3524`). So during the fbdev setup the callback finds no device and
delivers nothing, so the core vblank count cannot change, and the console-output wait
(`drm_fb_helper_fb_dirty`, `drm_fb_helper.c:327`, which holds `helper->lock` across the wait) times out
after 1 s and WARNs. The intermittency is the race between the damage work and the list add: a run where
the wait begins after the list add succeeds, a run where it begins before it times out.

Stock does not have this failure mode. Its vblank callback takes the crtc pointer from the KMS callback
argument (`nv_drm_crtc_vblank_callback`, `nvidia-drm-crtc.c:3282`), so delivery does not depend on the
device-list membership. Stock's own order is the same as ours — `drm_dev_register`, then the fbdev setup,
then the list add (`nvidia-drm-drv.c:2236`, `:2286`, `:2302-2305`) — so the difference is the lookup path,
not the order.

Corroborating measurements: [tests/drm-vblank-cadence.md](tests/drm-vblank-cadence.md) — in a run that
WARNed, the source delivered at mode cadence after registration while the wait inside the window timed out;
stock's arm delivered during its window and logged no WARN. Arm 1 reproduction: 1 of 6, then 2 of 14, then
3 of 8, all inside the insmod window; arm 2: 0. Control run (console output only after registration, so the
device is already on the list): no WARN from those outputs.

No code change was made to fit the measurement; the choice was put to the user and the parity shape was picked.

Fix implemented 2026-12-11: the KMS head state holds the crtc pointer for each head (`set_drm_crtc`, recorded
at crtc creation in `nv_rs_setup_kms_objects` and cleared in `nv_rs_drm_release` before the crtcs are
cleaned up), and `kms_vblank_work_fn` passes it to the callback, so delivery no longer resolves
`nv_rs_drm_devices`. Measured after the change with the same command: 25 valid runs, no WARN (of 28 runs,
3 produced no probe output and are not counted). Before the change the same command WARNed in 6 of 28 runs.

## Blocked

Stock's `-EBUSY` for a nonblocking commit needs its per-crtc flip queue, which the model does not have.
Stock's `get_vblank_timestamp` needs a vblank timestamp source the model does not have. The core's
`stall_checks` (which answers `-EBUSY` for a nonblocking commit that needs modeset) lives inside
`setup_commit), so it is not reached by our hook.

## Change history

- 2026-12-11: `nv_rs_atomic_commit` registered in place of `drm_atomic_helper_commit` — no vblank wait,
  event at flip completion. `vblank` parameter added (default 0, as stock) gating `enable_vblank`,
  `disable_vblank`, `drm_crtc_vblank_on`/`off`, `drm_vblank_init` and the event arm. `fbdev` default
  changed 0 → 1. Both decisions were the user's.
