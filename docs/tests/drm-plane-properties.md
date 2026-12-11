# DRM plane properties — both arms in the guests

Source: [drm-plane-properties.sh](drm-plane-properties.sh) (runs both arms),
[drm-plane-probe.c](drm-plane-probe.c) (the probe: formats per plane + property attachment).

## What it verifies

1. Whether the DRM core's alpha/blend-mode check (`validate_blend_mode_for_alpha_formats`,
   `/usr/src/linux/drivers/gpu/drm/drm_mode_config.c:873`, run for every plane from
   `drm_mode_config_validate` at `drm_dev_register`) fires for each arm.
2. Which property instances each plane actually has attached. The uapi has no way to ask that
   directly: kernel 7.3's `struct drm_mode_card_res` carries no property list, and
   `DRM_IOCTL_MODE_GETPROPERTY` reports a property's name and enum entries but never the objects it
   is attached to. So attachment is read through the atomic path — `drm_mode_atomic()` resolves a
   property with `drm_mode_obj_find_prop_id(obj, prop_id)`, which searches the object's own attached
   array and returns `-ENOENT` when the property is not attached. A `TEST_ONLY` commit therefore
   succeeds only for an attached property; another errno means attached-but-rejected. Property ids
   are found by scanning `GETPROPERTY` over ids 1..2048.

Expected from the source: our module warns for every plane (alpha formats, no property at all).
Stock should attach alpha + blend mode to its cursor and overlay planes and only rotation to its
primary planes (`__nv_drm_plane_create_alpha_blending_properties`, `nvidia-drm-crtc.c:3065`;
`__nv_drm_plane_create_rotation_property`, `:3101`), and the check should fire on stock's primary
planes too, because the KAPI hard-codes the primary layer to `OPAQUE` (`nvkms-kapi.c:1221`) while the
primary format mask holds alpha formats.

## Measured 2026-12-11 (oldbox, kernel 7.3.7-gentoo build #8, `0000:0e:00.0`)

**Arm 1 — `nvidia_rs_drm`: the check fires on all 8 planes, and no plane property exists.**

```
[    3.886826][  T180] nvidia_rs 0000:01:00.0: [drm] [PLANE:35:plane-0] pixel format with alpha exposed but blend mode not setup. Please fix.
... PLANE:37, 40, 42, 45, 47, 50, 52 (same line; 8 planes = 4 heads x primary + cursor)
properties=34          # none of them is alpha, pixel blend mode or rotation
plane 35: formats=9 alpha=yes possible_crtcs=0x1
plane 37: formats=1 alpha=yes possible_crtcs=0x1
... 40, 42, 45, 47, 50, 52 (same: every plane, no property attached)
```

Log: `reports/vfio-guest-0000_0e_00_0-rust.log`.

**Arm 2 — stock `nvidia-drm`: the check never runs, so it cannot warn.**

Stock loads once `cec`, `wmi`, `video`, `ttm`, `drm_ttm_helper`, `drm_display_helper` are staged
(the earlier run of this test could not load it; that is superseded). Its probe output:

```
crtcs=4 connectors=4
properties=633            # 8 instances each of alpha, pixel blend mode, rotation
plane 64:  formats=26 alpha=yes possible_crtcs=0x1  rotation:193=rejected  alpha:198=not-attached  pixel blend mode:199=not-attached
plane 194: formats=1  alpha=yes possible_crtcs=0x1  rotation:193=not-attached  alpha:198=attached  pixel blend mode:199=attached
plane 201: formats=26 alpha=yes possible_crtcs=0x1  rotation:240=rejected  alpha:238=attached  pixel blend mode:239=attached
plane 241: formats=26 alpha=yes possible_crtcs=0x2  rotation:370=rejected  alpha:375=not-attached  pixel blend mode:376=not-attached
plane 371: formats=1  alpha=yes possible_crtcs=0x2  rotation:370=not-attached  alpha:375=attached  pixel blend mode:376=attached
plane 378: formats=26 alpha=yes possible_crtcs=0x2  rotation:417=rejected  alpha:415=attached  pixel blend mode:416=attached
plane 418: formats=26 alpha=yes possible_crtcs=0x4  rotation:547=rejected
plane 548: formats=1  alpha=yes possible_crtcs=0x4  alpha:552=attached  pixel blend mode:553=attached
plane 555: formats=26 alpha=yes possible_crtcs=0x4  rotation:594=rejected  alpha:592=attached  pixel blend mode:593=attached
plane 595: formats=26 alpha=yes possible_crtcs=0x8  rotation:724=rejected
plane 725: formats=1  alpha=yes possible_crtcs=0x8  alpha:729=attached  pixel blend mode:730=attached
plane 732: formats=26 alpha=yes possible_crtcs=0x8  alpha:769=attached  pixel blend mode:770=attached  rotation:771=rejected
```

Per head the three planes are primary (26 formats, `possible_crtcs` set by
`drm_crtc_init_with_planes`), cursor (1 format), overlay (26 formats). So stock's rule, measured:

| plane type | formats | alpha | pixel blend mode | rotation |
|---|---|---|---|---|
| primary (64, 241, 418, 595) | 26 | no | no | yes |
| cursor (194, 371, 548, 725) | 1 | yes | yes | no |
| overlay (201, 378, 555, 732) | 26 | yes | yes | yes |

That matches the open tree: primary gets only `OPAQUE`, so neither alpha nor blend mode; cursor and
overlay get both premult and non-premult, so both properties; rotation is skipped for cursor planes
because `nv_drm_plane_create` passes `validLayerRRTransforms = 0x0` for them.

`rejected` means the property was found on the object (so it is attached) and the value the property
itself reported was refused afterwards; for rotation the value was `rotate-0`.

Stock's primary planes do satisfy the check's condition — alpha formats exposed, no blend mode
property — so the check would warn for them. It does not, because `drm_mode_config_validate` is called
only `if (!driver->load)` (`/usr/src/linux/drivers/gpu/drm/drm_drv.c:1076`), and stock's
`nv_drm_driver` has `.load = nv_drm_load_noop` (`nvidia-drm-drv.c:2123`). Our module has no `.load`
(`kernel-open/nvidia-drm/nvidia_rs_drm.c:3037`), so the core validates it and warns. The arms differ
in the driver struct, not in the primary-plane format list.

Log: `reports/vfio-guest-0000_0e_00_0-stock.log`.

## Crash measured 2026-12-11 (stock guest, recorded as measured)

The variant of the probe that tests **every** property against every plane panicked the stock guest.
The first plane tested (64, a primary plane) has the core `SRC_X` property attached, so the
`TEST_ONLY` commit reached the driver's atomic check:

```
Oops: divide error: 0000 [#1] SMP
RIP: 0010:nvAssignScalerTaps+0x24/0xc0 [nvidia_modeset]
Call Trace:
  nvEvoComputeWindowScalingTapsC5+0xbd/0x270 [nvidia_modeset]
  nvUpdateFlipEvoHwState+0x11f/0xd30 [nvidia_modeset]
  nvAssignNVFlipEvoHwState+0x6d/0xd0 [nvidia_modeset]
  nvFlipEvo+0x694/0xd80 [nvidia_modeset]
  nvHsIoctlFlip+0x6ce/0xe50 [nvidia_modeset]
  nvKmsIoctl+0x123/0x310 [nvidia_modeset]
  nvkms_ioctl_from_kapi_try_pmlock+0x57/0x90 [nvidia_modeset]
  nvKmsKapiSetSemaphoreSurfaceValue+0x3ba6/0x4e70 [nvidia_modeset]
  nv_drm_framebuffer_create+0x105f/0x11a0 [nvidia_drm]
  drm_atomic_check_only+0x5cf/0xa00
  drm_mode_atomic_ioctl+0x87c/0xde0
Kernel panic - not syncing: Fatal exception
```

Cause: the scaling-taps computation divides by the surface size, and a plane state with no crtc and no
fb has size 0. So any attached property on a stock primary plane, set through the atomic path, reaches
that division. The recorded run tests only the three property names, which keeps the driver check off
for primary planes (nothing of those three is attached there, so `-ENOENT` returns before the check)
and completed on all 12 planes.

The host was not touched: the panic is inside the disposable guest, no host module is loaded, and the
health check after the run showed `tainted` 4160 with no driver task in state `D`.

## Still open

Under stock's rule our primary planes would still expose alpha formats with no blend mode property, so
the warning would persist for them unless the driver struct also matches stock's `.load` hook. That is
the item to decide before the property rule is implemented.
