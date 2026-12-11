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

**Arm 1 — `nvidia_rs_drm` before the property rule was implemented: the check fired on all 8 planes,
and no plane property existed.** Re-run after the implementation: see the section below.

```
[    3.886826][  T180] nvidia_rs 0000:01:00.0: [drm] [PLANE:35:plane-0] pixel format with alpha exposed but blend mode not setup. Please fix.
... PLANE:37, 40, 42, 45, 47, 50, 52 (same line; 8 planes = 4 heads x primary + cursor)
properties=34          # none of them is alpha, pixel blend mode or rotation
plane 35: formats=9 alpha=yes possible_crtcs=0x1
plane 37: formats=1 alpha=yes possible_crtcs=0x1
... 40, 42, 45, 47, 50, 52 (same: every plane, no property attached)
```

Log: `reports/vfio-guest-0000_0e_00_0-rust.log`.

## Regression pass 2026-12-11

Unchanged on both arms: arm 1 `properties=58 planes=8` with the blend-mode check firing on the four
alpha-exposed primary planes (35, 46, 57, 68); arm 2 `properties=633 planes=12`; both arms
`crtcs=4 connectors=4`.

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

## Measured 2026-12-11 after the property rule was implemented

Both arms re-run with the same probe. Arm 1 is the module after `nv_rs_setup_plane_properties`, the
caps-derived format lists, and the blend-mode mapping were added; arm 2 is stock, unchanged.

**Arm 1 — `nvidia_rs_drm`: the check now fires only on the 4 primary planes.**

```
properties=42          # 4 alpha + 4 pixel blend mode, one pair per cursor plane
planes=8               # 4 primary + 4 cursor, no overlay plane
plane 35 (primary): formats=14 alpha=yes  alpha/pixel blend mode: not attached
plane 37 (cursor):  formats=1  alpha=yes  alpha:39=attached  pixel blend mode:40=attached
plane 42/49/56 (primary): formats=14, no property attached
plane 44/51/58 (cursor):  formats=1, each attached to its own pair (46/47, 53/54, 60/61)
```

The warning lines are `PLANE:35, 42, 49, 56` only — the cursor planes are silent now, because stock's
condition (both surface-alpha variants in the cursor mask) creates their properties. The primary planes
still warn: the model cannot establish `validLayerRRTransforms`, so they get no rotation property either,
and the core validation runs because the module has no `.load` hook.

Arm 1's primary format list is 14 entries, the single-plane formats of the model's caps mask mapped
through stock's table; arm 2's is 26, the display netlist format table. That difference stays
unattributed — the model has no source for the netlist table.

Log: `reports/vfio-guest-0000_0e_00_0-rust.log`.

**Arm 2 — stock `nvidia-drm`: re-measured 2026-12-11 with the fixed run script, identical to the run
above** — 12 planes, 633 properties, the same per-plane attachment map (primary rotation only, cursor
alpha + blend mode, overlay alpha + blend mode + rotation), 26 formats per primary/overlay plane.
Stock loaded cleanly in the guest once the run script staged its modules at the paths the kernel
installs them to, so stock's plane setup did run this time.

Both arms print `cap cursor hotspot: Operation not supported`, so the cursor-hotspot client cap is not
a divergence: the core refuses it unless the driver sets `DRIVER_CURSOR_HOTSPOT`
(`/usr/src/linux/drivers/gpu/drm/drm_ioctl.c:367`, `include/drm/drm_drv.h:119`), and neither driver sets
it. Stock's `driver_features` are `SYNCOBJ | SYNCOBJ_TIMELINE | GEM | RENDER` plus `MODESET | ATOMIC`
(`nvidia-drm-drv.c:2054-2061`, `:2161`); ours are the same set (`nvidia_rs_drm.c:3271`, `:3566`).
`DRIVER_PRIME` is gone from this kernel, so stock's guarded `DRIVER_PRIME` line contributes nothing.

Log: `reports/vfio-guest-0000_0e_00_0-stock.log`.

The blend-mode mapping itself is not observable through this probe: it changes what the driver would
send to NVKMS as `compMode`, and the model has no flip path carrying composition params, so the probe
can only show that a property value the mapping can produce is accepted by the atomic check.

## Run-script fixes measured 2026-12-11

The run script staged `cec`, `wmi` and `drm_display_helper` at `drivers/acpi/`, which is not where this
kernel installs them: `wmi` is `drivers/platform/wmi/wmi.ko.gz`, `cec` is
`drivers/media/cec/core/cec.ko.gz`, the display helper is `drivers/gpu/drm/display/`. On build #8 the
failed `gunzip` left empty `.ko` files in `tmp/drm-measure`, so the next run's busybox `insmod` reported
`short read` and stock's insmod chain broke at `video` (`Unknown symbol wmi_evaluate_method`) and then at
`nvidia_modeset` (`acpi_video_register_backlight`, `__acpi_video_get_backlight_type`). The script now
clears `tmp/drm-measure/*.ko` first, stages only modules the kernel actually builds as modules, and
skips a module in the guest command when it was not staged. `DRM_FBDEV_EMULATION` is `y`, so
`drm_fbdev_ttm_driver_fbdev_probe` comes from the guest kernel image and needs no staging.

The guest command is written verbatim into the guest's busybox init, so a shell function defined in the
run script is not available there (`/init: line 90: load: not found`) and a trailing `;` before the next
command is a syntax error (`/init: line 76: syntax error`, which panicked the guest). The command is now
built as plain `insmod` calls joined by `; `.

`passed:false` on both arms is the harness's unload check, not the measurement: `rmmod nvidia_rs`
reports `Resource temporarily unavailable` because the harness still holds the device open. Both arms
completed their guest run with rc 0 in the measured run.
## Measured 2026-12-11 — re-run after the color properties

Arm 1 `properties=58`: the 42 measured above plus 16. The core creates one property per call, so that is 8
`COLOR_ENCODING` and 8 `COLOR_RANGE`, one pair per plane. Arm 2 `properties=633`, unchanged, because stock
already created them.

The first run did not show attachment per plane: the guest runs `tmp/drm-measure/drm-plane-probe`, and the
run script did not compile it, so the binary from an earlier run printed only the names it was built with. The
script now compiles the probe from the source.

Re-run 2026-12-11 with the probe compiled in the run — attachment per plane, both arms:

- Arm 1: every one of the 8 planes has its own `COLOR_ENCODING` and `COLOR_RANGE` instance attached (property
  ids 37/38, 41/42, 48/49, 52/53, 59/60, 63/64, 70/71, 74/75). The core creates one property per call, so each
  plane gets its own instance. The primary planes still have no alpha, blend mode or rotation, as stock's rule
  requires; the cursor planes keep alpha + blend mode.
- Arm 2: all 12 planes have their own pair attached (66/67, 196/197, 203/204, 243/244, 373/374, 380/381,
  420/421, 550/551, 597/598, 727/728, 734/735), so the color properties are parity on every plane type.
- Connector count in the same run: arm 1 `crtcs=4 connectors=4`, arm 2 `crtcs=4 connectors=4`. Arm 1 had
  reported 8 before the displayId grouping in `kms_query_connectors` — see `docs/DRM_CONNECTORS.md`.

`passed: false` on both arms is the harness's unload check, not the measurement: `run_vfio_guest.py` counts
`passed` only when `rmmod_ok` holds, and `rmmod` reports `Resource temporarily unavailable` because the harness
still holds the device open. Both arms ran to completion with rc 0.

## Still open

- Rotation: stock establishes `validLayerRRTransforms` from the display netlist's HV-flip capability
  (`nvkms-evo3.c:5796-5831`); the model has no source for it, so `layer_rr_transforms` stays 0 and no
  plane gets a rotation property. Unattributed.
- Plane count: stock has 4 overlay planes, our module has none, so 12 vs 8. Not implementable here —
  the count comes from `pResInfo->numLayers[head]` (netlist), the model has one window per head and no
  layer to window mapping, so an overlay plane would have no window to program. See
  `docs/DRM_PLANE_PROPERTIES.md`.
- Format list: stock's mask is the netlist format table (26 formats); ours is the set the model's surface
  layer can back, single-plane only (14). Unattributed.
- The warning persists for the primary planes because the module has no `.load` hook, which is the
  deliberate choice: keeping the core validation running keeps the gap visible.
- VESA fallback modes when no EDID is present: the 36-entry table is open-tree data, the gate that decides which
entries appear is not. Recorded and left as is by the user on 2026-12-11; see `docs/DRM_PLANE_PROPERTIES.md`.
- Color properties: implemented 2026-12-11 (`nv_rs_create_color_properties`, stock's masks and defaults from
`nvidia-drm-crtc.c:3233-3243`) and measured on both arms — attached on all 8 of our planes and all 12 of
stock's. Stock's vendor properties (LUT, CTM, input colorspace, color pipelines) stay unimplemented: no
color-management path. See `docs/DRM_PLANE_PROPERTIES.md`.
- Composition is implemented and pinned offline by
  [drm-composition-encoding.md](drm-composition-encoding.md); the pushed method values cannot be read
  from user space or from the guest, so this probe cannot show them. The `xEmulatedSurfaceMemoryFormats
  factor override is not implemented (netlist set).
