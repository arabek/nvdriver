# DRM flip event — both arms in the guest

Source: [drm-flip-event.sh](drm-flip-event.sh), [drm-flip-event.c](drm-flip-event.c).

## What it verifies

That a commit asking for a page-flip event delivers it on both arms, and whether the commit itself
waits for a vblank before returning. The event flag is the only way user space can see the difference
between stock's commit shape and ours: stock's `atomic_commit` is its own (`nv_drm_atomic_commit`,
`nvidia-drm-drv.c:155`) and never waits for a vblank count, while ours is the core helper
(`drm_atomic_helper_commit`, `nvidia_rs_drm.c:2657`) whose commit tail calls
`drm_atomic_helper_wait_for_vblanks` (1 s, WARN on timeout).

The probe enables the crtc with `SETCRTC`, then commits the cursor plane with
`DRM_MODE_PAGE_FLIP_EVENT` and polls the card fd for 3 s. `GETPLANE` in the uapi has no property list
(`struct drm_mode_get_plane` has no `count_properties`), so property ids come from the global
`GETPROPERTY` scan; the response struct must be zeroed on every call, because the ioctl writes
`count_enum_blobs` back into it and a reused struct makes the next call copy enums into a null
`enum_blob_ptr` and fail with `EFAULT`.

## Measured 2026-12-11 — both arms deliver the event

```
arm 1: event commit (cursor plane on crtc 45, plane 39): commit returned ok, event type=0x2 len=32, delivered
arm 2: event commit (cursor plane on crtc 200, plane 194): commit returned ok, event type=0x2 len=32, delivered
```

`type=0x2` is `DRM_EVENT_FLIP_COMPLETE` (`uapi/drm/drm.h:1402`), `len=32` is
`struct drm_event_vblank`. Both arms also delivered the event of the second commit.

Where each arm's event comes from:

- Arm 1: `nv_rs_crtc_atomic_flush` arms the event when `drm_crtc_vblank_get` succeeds
  (`nvidia_rs_drm.c:2949`), so the event is delivered by the core when a vblank reaches it
  (`drm_handle_vblank_events`). The event arrived within the first 100 ms poll, so the model's vblank
  work delivered in this run.
- Arm 2: stock delivers the event in its own commit path, immediately when the vblank module parameter
  is off, which is its default (`nvidia-drm-os-interface.c:47`; `nvidia-drm-modeset.c:888-895`). Stock
  arms an event on the core vblank only when the parameter is on.

No vblank wait happened in this run on either arm, because the event commit is a cursor-plane-only
change on an active crtc: `drm_atomic_helper_check` marks it `legacy_cursor_update` and
`drm_atomic_helper_wait_for_vblanks` returns early (`drm_atomic_helper.c:1901-1903`). With a full
modeset commit the same wait runs and times out on arm 1 — measured in
[drm-fbdev-console.md](drm-fbdev-console.md), where four commits each waited 1 s and WARNed.

## Blocked

Nothing here is blocked. What stays open is the commit-path shape, which is the user's decision:
[../DRM_COMMIT_PATH.md](../DRM_COMMIT_PATH.md).
