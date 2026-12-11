# DRM flip event — both arms in the guest

Source: [drm-flip-event.sh](drm-flip-event.sh), [drm-flip-event.c](drm-flip-event.c).

## What it verifies

That a commit asking for a page-flip event delivers it on both arms, and that the commit does not wait for
a vblank before returning. The probe prints the commit duration because the vblank wait showed up there as
1 s before the commit-path change. The event flag is the only way user space can see the difference between
stock's commit shape and the core helper's: stock's `atomic_commit` is its own
(`nv_drm_atomic_commit`, `nvidia-drm-drv.c:155`) and never waits for a vblank count, while the core
helper's commit tail calls `drm_atomic_helper_wait_for_vblanks` (1 s, WARN on timeout).

The probe enables the crtc with `SETCRTC`, then commits the cursor plane with
`DRM_MODE_PAGE_FLIP_EVENT` and polls the card fd for 3 s. `GETPLANE` in the uapi has no property list
(`struct drm_mode_get_plane` has no `count_properties`), so property ids come from the global
`GETPROPERTY` scan; the response struct must be zeroed on every call, because the ioctl writes
`count_enum_blobs` back into it and a reused struct makes the next call copy enums into a null
`enum_blob_ptr` and fail with `EFAULT`.

## Measured 2026-12-11 — after the commit-path change

```
arm 1: event commit (cursor plane on crtc 45, plane 39): commit returned ok in 0 ms, event type=0x2 len=32, delivered
arm 1: second event commit: ok in 0 ms, event delivered
arm 2: event commit (cursor plane on crtc 200, plane 194): commit returned ok in 14 ms, event type=0x2 len=32, delivered
arm 2: second event commit: ok in 0 ms, event delivered
```

`type=0x2` is `DRM_EVENT_FLIP_COMPLETE` (`uapi/drm/drm.h:1402`), `len=32` is
`struct drm_event_vblank`. Neither arm logged a WARN in this run. Arm 1's commit returns without a vblank
wait now that its own commit hook is registered (`nv_rs_atomic_commit`):
[../DRM_COMMIT_PATH.md](../DRM_COMMIT_PATH.md).

Event source on arm 1 with the `vblank` parameter off (the default): `nv_rs_crtc_atomic_flush` sends the
event at the point the flip completes, which is stock's rule with the parameter off. With `vblank=1` the
event is armed on the core vblank instead and was still delivered in five runs; the console-output path
(`drm_fb_helper_fb_dirty`, `drm_fb_helper.c:327`) waits one vblank per output when the parameter is on,
and that wait timed out once (WARN at `drm_crtc_wait_one_vblank`, `drm_vblank.c:1329`) and succeeded in
the three runs after it. Cause established: the vblank callback resolves the device from
`nv_rs_drm_devices`, and the device is not on that list until after the fbdev setup, so no vblank can reach
the core during the setup window — [../DRM_COMMIT_PATH.md](../DRM_COMMIT_PATH.md). Stock's callback gets the
crtc from the KMS callback argument, so it does not depend on the list, and it logged no WARN.

## Measured 2026-12-11 — before the change

Both arms delivered the event within the first 100 ms poll, arm 1 through the core because a vblank reached
it. No vblank wait happened there because the event commit is a cursor-plane-only change on an active crtc:
`drm_atomic_helper_check` marks it `legacy_cursor_update` and `drm_atomic_helper_wait_for_vblanks`
returns early (`drm_atomic_helper.c:1901-1903`). With a full-modeset commit the same wait ran on arm 1:
four commits each waited 1 s and WARNed — [drm-fbdev-console.md](drm-fbdev-console.md).

## Regression pass 2026-12-11 (after the vblank lookup change)

Both arms unchanged: arm 1 commit ok in 0 ms and event delivered, twice; arm 2 14 ms then 0 ms, event
delivered twice. No WARN on either arm. One arm-1 run logged `nvidia_rs_drm: head 0 disable commit failed
(-16)`, which also appeared in runs before the change — that is the `nv_rs_crtc_atomic_disable` retry path
giving up after three `-EBUSY` answers, not a vblank effect.

## Blocked

Nothing here is blocked. Stock's `-EBUSY` for a nonblocking commit needs its per-crtc flip queue, which
the model does not have.
