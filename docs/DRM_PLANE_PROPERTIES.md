# DRM plane properties — the alpha/blend-mode divergence

Read before answering a DRM-side parity question, before changing the format lists in
`kernel-open/nvidia-drm/nvidia_rs_drm.c`, or before adding a plane property.

## What the dmesg line is

`pixel format with alpha exposed but blend mode not setup. Please fix` is printed by the DRM core in
`validate_blend_mode_for_alpha_formats` (`/usr/src/linux/drivers/gpu/drm/drm_mode_config.c:873`), called for
every plane from `drm_mode_config_validate` (line 880, plane loop at line 939) during `drm_dev_register`. The
check returns early when `plane->blend_mode_property` is already set, and `drm_mode_config_validate` returns
early when `DRIVER_MODESET` is not set. The check comes from kernel commit `860e748bddcc` ("drm: ensure blend
mode supported if pixel format with alpha exposed") — other drivers (virtio, stm, meson) got property-adding
patches because of it.

It is a true report about `nvidia-rs-drm`, not kernel noise:

- `nv_rs_primary_formats` (`nvidia_rs_drm.c:506`) and `nv_rs_cursor_formats` (`:522`) expose alpha formats:
  `ARGB8888`, `ABGR8888`, `ABGR2101010`, `ABGR16161616F`.
- The module creates **no plane property at all** — the only property call in the whole module is the EDID blob
  on connectors (`:2774`). No alpha, no blend mode, no rotation, no zpos, no color properties.
- `nv_rs_plane_atomic_update` (`:2497`) does nothing, so a blend mode set by userspace could not be applied
  even if the property existed. Stock maps `DRM_MODE_BLEND_PREMULTI` / `COVERAGE` / `PIXEL_NONE` to
  `NVKMS_COMPOSITION_BLENDING_MODE_PREMULT_ALPHA` / `NON_PREMULT_ALPHA` / `OPAQUE` and `plane->alpha` to
  `surfaceAlpha` (`nvidia-drm-crtc.c:325-380`).

So the warning names a real gap: our planes advertise alpha formats while userspace has no way to choose how
the alpha is blended.

## Stock's rule is conditional

`__nv_drm_plane_create_alpha_blending_properties` (`nvidia-drm-crtc.c:3065`, called at `:3257`) creates the
blend mode property only when the layer's `validCompositionModes` holds **both** premult and non-premult
variants:

- Cursor plane: evo3's cursor caps hold both (`NV_EVO3_SUPPORTED_CURSOR_COMP_BLEND_MODES`, `nvkms-evo3.h:39`),
  so stock's cursor plane gets the property and stays silent. Our cursor plane exposes `ARGB8888` with no
  property, so it warns.
- Primary plane: the KAPI hard-codes `validCompositionModes = NVBIT(OPAQUE)` for the primary layer
  (`nvkms-kapi.c:1221`), so stock's primary plane gets **no** alpha and **no** blend mode property — only
  rotation. `drm_plane_create_alpha_property` needs both surface-alpha variants, which the primary layer
  does not have.
- Rotation is created for primary and overlay planes but not for cursor planes, because
  `nv_drm_plane_create` passes `validLayerRRTransforms = 0x0` for cursor planes (`nvidia-drm-crtc.c:3147`).

Measured 2026-12-11 in the guests (record:
[tests/drm-plane-properties.md](tests/drm-plane-properties.md)): stock attaches alpha + blend mode + rotation
to overlay planes, alpha + blend mode to cursor planes, and rotation only to primary planes. Our module
creates no plane property at all, so the check fires on all 8 planes.

Stock's primary planes still expose alpha formats with no blend mode property, so the check's condition
holds for them too; it never runs for stock because `drm_mode_config_validate` is called only
`if (!driver->load)` (`/usr/src/linux/drivers/gpu/drm/drm_drv.c:1076`) and stock's `nv_drm_driver` has
`.load = nv_drm_load_noop` (`nvidia-drm-drv.c:2123`). Our module has no `.load` (`nvidia_rs_drm.c:3037`),
so the core validates it. The arms differ in the driver struct, not in the primary-plane format list.

That is the structural difference to close: stock's per-plane format list is the runtime nvkms layer-caps
mask (`pResInfo->supportedSurfaceMemoryFormats[layer]` mapped through `nvkms_to_drm_format[]`), while ours is
a hardcoded table. The evo3 caps loop ORs every hardware-supported format into every layer
(`nvkms-evo3.c:5789`), which is why stock's primary plane holds 26 formats and ours 9.

Fixing the warning by dropping alpha formats from our lists would be wrong: it would silence the check while
moving the format list further from stock's. The parity fix is stock's own rule — formats per layer from the
nvkms caps, property creation under stock's conditions, and the blend-mode to composition-mode mapping in the
atomic path.

## It cannot move the FB region numbers

`nvidia-rs-drm` issues no RM control call at all (`nvidia_rs_drm.c` contains no control call), and the FB
region rows are built at memory-manager init from the WPR layout before any DRM client exists. The DRM
warning is a separate parity item; it does not explain the 40,960 KiB carveout split or the FECS alignment.
