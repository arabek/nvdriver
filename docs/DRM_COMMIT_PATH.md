# DRM commit path — where the arms differ

Read before changing `mode_config.funcs.atomic_commit`, before answering a vblank question, or before
changing the fbdev module-parameter default.

## Stock's commit is its own; ours is the core helper

Stock registers `nv_drm_atomic_commit` as `drm_mode_config_funcs.atomic_commit`
(`nvidia-drm-drv.c:155`). Its shape: `drm_atomic_helper_swap_state`, update the legacy state, apply the
modeset config (the flip itself, synchronous through nvkms), deliver the flip event, then wait for its
own flip queue to drain — `wait_event_timeout(nv_dev->flip_event_wq, list_empty(&nv_crtc->flip_list), 3 * HZ)`
(`nvidia-drm-modeset.c:917-924`). It never waits for a DRM vblank count to change.

Ours registers the core helper (`drm_atomic_helper_commit`, `nvidia_rs_drm.c:2657`), whose commit tail
calls `drm_atomic_helper_wait_for_vblanks` (`drm_atomic_helper.c:1927`): up to 1 s per crtc in the state,
`WARN` on timeout. That wait is a divergence, not a symptom: stock has no equivalent wait, so stock never
warns and never delays a commit by a vblank.

Event delivery follows from the same shape. Stock sends the flip event at the point the flip completes
when the `vblank` module parameter is off, which is its default (`nvidia-drm-os-interface.c:47`,
`nvidia-drm-modeset.c:888-895`); it arms the event on the core vblank only when the parameter is on.
Ours always arms it (`nv_rs_crtc_atomic_flush`, `nvidia_rs_drm.c:2949`), so an event reaches user space
only when a vblank reaches the core.

## Vblank

Stock calls `drm_vblank_init` in both branches (`nvidia-drm-drv.c:1003-1013`): with the parameter on it
also starts the vblank workthread; otherwise it initializes the core arrays only when
`NV_DRM_CRTC_STATE_HAS_NO_VBLANK` is not defined. Its `enable_vblank` returns `-ENODEV` when the
parameter is off (`nvidia-drm-crtc.c:2650`), so with the default there is no vblank source at all.

Ours has a vblank source of its own: `kms_enable_vblank` queues a per-head delayed work at the mode rate
(`kms_vblank_delay_jiffies`), and the work calls the DRM callback each pass while enabled
(`kms_vblank_work_fn`), which runs `drm_crtc_handle_vblank`. For a physical card the work also tracks real
hardware vblank IRQs (`hw_vblank_seq`, `kms_vblank_irq_trampoline`) and backs off the synthetic cadence
while they keep arriving.

Measured 2026-12-11: the delivery path works — a cursor-plane commit with
`DRM_MODE_PAGE_FLIP_EVENT` delivered `DRM_EVENT_FLIP_COMPLETE` on both arms within 100 ms
([tests/drm-flip-event.md](tests/drm-flip-event.md)); that commit is a legacy cursor update, so the core's
vblank wait was skipped there. In the fbdev run, four full-modeset commits on our arm each waited 1 s and
WARNed, while stock committed with no wait at all
([tests/drm-fbdev-console.md](tests/drm-fbdev-console.md)). Why no vblank reached the core in that run is
not attributed.

## fbdev default

Stock's `fbdev` parameter defaults to 1 (`nvidia-drm-os-interface.c:46`, the description says "default (1)");
ours defaults to 0. With the parameter passed explicitly, our arm produces the same `fb0` as stock, so the
path itself is parity; only the default differs. Measured in the guest:
[tests/drm-fbdev-console.md](tests/drm-fbdev-console.md).

## Open decision (put to the user 2026-12-11)

1. Commit shape: implement our own commit mirroring stock's (no vblank wait, event delivered when the flip
   completes), or keep the core helper and make the vblank source deliver reliably.
2. `fbdev` default: match stock's 1, or keep 0.

Neither is implemented; both are recorded as open.
