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

It is a true report about `nvidia-rs-drm`, not kernel noise.

After the rule was implemented (2026-12-11) the module does what stock does, and the warning now fires only
on the 4 primary planes:

- Plane format lists come from the caps mask mapped through stock's `nvkms_to_drm_format[]`
  (`nv_rs_format_list_from_mask`), not from a hardcoded table. The model's mask is the set its surface layer
  can back, single-plane only, because `register_surface` rejects multi-plane formats — so the YUV entries in
  the table never appear, and the list is 14 formats against stock's 26. Stock's mask is the display netlist
  format table, which the model has no source for: unattributed.
- Properties are created under stock's conditions: `nv_rs_create_alpha_blending_properties` (alpha needs the
  surface-alpha pair, blend mode alone needs the per-pixel-alpha pair) and `nv_rs_create_rotation_property`
  (only when the RR-transform mask is non-empty), applied per plane by `nv_rs_setup_plane_properties`. Cursor
  planes get alpha + blend mode; the model cannot establish `layer_rr_transforms`, so no plane gets rotation.
- `nv_rs_plane_comp_mode` carries stock's blend-mode mapping (property pair → surface-alpha pair, else the
  per-pixel-alpha pair, else the plane's default composition mode). It is validated in
  `nv_rs_plane_atomic_check`, and `nv_rs_plane_comp_params` adds the plane-wide alpha (only in the
  surface-alpha branch, as stock does) and is read by `nv_rs_crtc_atomic_flush`, which carries the params
  in `struct nv_rs_kms_comp_params` on the commit. See the application section below.

The primary planes still warn because they expose alpha formats with no blend mode property, which is exactly
stock's primary-layer rule; the check runs for us because the module has no `.load` hook (see below).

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
to overlay planes, alpha + blend mode to cursor planes, and rotation only to primary planes. Before the rule
was implemented our module created no plane property at all and the check fired on all 8 planes; after it, the
cursor planes match stock's rule (alpha + blend mode attached) and the check fires only on the 4 primary
planes, which stay without rotation because the model has no RR-transform source. Stock's overlay planes have
no counterpart in our module, so the plane count stays 12 vs 8.

Stock's primary planes still expose alpha formats with no blend mode property, so the check's condition
holds for them too; it never runs for stock because `drm_mode_config_validate` is called only
`if (!driver->load)` (`/usr/src/linux/drivers/gpu/drm/drm_drv.c:1076`) and stock's `nv_drm_driver` has
`.load = nv_drm_load_noop` (`nvidia-drm-drv.c:2123`). Our module has no `.load` (`nvidia_rs_drm.c:3037`),
so the core validates it. The arms differ in the driver struct, not in the primary-plane format list.

The structural difference is now the format-list *source*, not the code path: stock's per-plane list is the
runtime nvkms layer-caps mask (`pResInfo->supportedSurfaceMemoryFormats[layer]` mapped through
`nvkms_to_drm_format[]`), the evo3 caps loop ORs every hardware-supported format into every layer
(`nvkms-evo3.c:5789`), and the masks live in `NvRsKmsGpuCaps` / `struct nv_rs_kms_gpu_caps`. The caps fields
for the format mask, the per-plane-type blend-mode masks and `layer_rr_transforms` are the model's side of
that rule; the constants in `nv_rs_kms_abi.h` and the `NVKMS_BLEND_*` constants in
`src/nvidia/kernel/modeset_ffi.rs` must stay in step.

Fixing the warning by dropping alpha formats from our lists would be wrong: it would silence the check while
moving the format list further from stock's.

## Color properties (implemented 2026-12-11)

`nv_rs_create_color_properties` matches stock's call in `nv_drm_plane_create` (`nvidia-drm-crtc.c:3233-3243`):
encodings BT601|BT709|BT2020, ranges FULL|LIMITED, defaults BT709 and FULL, created for every plane including
cursor planes, before the alpha/blend-mode pair and rotation as stock's order does. In kernel 7.3 the property
names are `COLOR_ENCODING` and `COLOR_RANGE` (`/usr/src/linux/drivers/gpu/drm/drm_color_mgmt.c:563`, `:582`);
the enum values are 0,1,2 for the encodings and 0,1 for the ranges (`include/drm/drm_color_mgmt.h:103-113`).

The values are inert here, and that is the invariant to keep: stock maps them into the layer config only when
the framebuffer format is YUV (`nvidia-drm-crtc.c:1386-1397`), and the model's format lists are single-plane
only, so no YUV format can reach the mapping. Stock's vendor properties (`nv_drm_plane_install_properties`,
`nvidia-drm-crtc.c:2928`) — input colorspace, CTM, the LUT set, color pipelines — are not implementable: they
need a color-management path the model does not have, which is why the measured counts stay 633 (stock) vs 42
(ours, before this change); the run after it is not measured yet.

The probe tests the two names on every plane. A `TEST_ONLY` commit with no crtc and no fb does not reach the
driver's plane check, so it does not re-run the scaling-taps divide-by-zero recorded in
[tests/drm-plane-properties.md](tests/drm-plane-properties.md). The measurement is pending.

## Applying the blend mode

Composition is programmed on two paths, and the encoding is only valid for the KAPI shape.

- Window (primary plane): three methods on the window channel — `NVC37E_SET_COMPOSITION_CONTROL`
  `0x2ec`, `..._CONSTANT_ALPHA` `0x2f0`, `..._FACTOR_SELECT` `0x2f4` (`clc37e.h`, the same offsets on
  every window channel class) — pushed before `WIN_UPDATE`, because `nvFlipEvoHwStateC5` runs
  `UpdateCompositionC5` before `EvoFlipC5Common`.
- Cursor plane: one head-bank method, `NVC37D_HEAD_SET_CONTROL_CURSOR_COMPOSITION`
  (`0x20a0 + head * 0x400`, i.e. `0xa0` inside the bank), `nvkms-evo3.c:6189-6236`. The cursor caps have
  no TRANSPARENT mode, so OPAQUE plus the four alpha modes cover the set.

Two invariants come from the KAPI shape, not from the switch: KAPI copies only `blendingMode[1]` into a
zeroed `compParams` (`nvkms-kapi.c:2870-2872`), so the no-match half is always OPAQUE and contributes
`src_no_match = ONE` for every mode; and `colorKeySelect` is always DISABLE for a KAPI plane, so the four
`NVC37E_SET_KEY_*` methods are not pushed. Depth is passed as 0 and NVKMS turns it into
`NVKMS_MAX_LAYERS_PER_HEAD - layer` (`nvkms-hw-flip.c:1007`), which is 8 for the primary layer. The
alpha-channel factor fields of `SET_COMPOSITION_FACTOR_SELECT` (19:16, 23:20, 27:24, 31:28) are not
written by stock, so they stay 0.

Not implemented: the `xEmulatedSurfaceMemoryFormats` override (`nvkms-evo3.c:4800-4825`), which rewrites
the factors to `K1`/`NEG_K1` for formats in that set — the set is netlist data the model has no source for.

Not a divergence, checked 2026-12-11: `DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT` returns `-EOPNOTSUPP` on both
arms, because the core requires `DRIVER_CURSOR_HOTSPOT` (`drm_ioctl.c:367`, `include/drm/drm_drv.h:119`)
which neither stock's `driver_features` (`nvidia-drm-drv.c:2054-2061`) nor ours (`nvidia_rs_drm.c:3271`)
set; `DRIVER_PRIME` no longer exists in this kernel, so stock's guarded line contributes nothing.
The values are pinned by `nvdisp_pushbuf.rs::tests::composition_encoding_matches_update_composition_c3`
and cross-checked against the headers in [tests/drm-composition-encoding.md](tests/drm-composition-encoding.md).
The pushed method values are not readable from user space or from the guest, so the guest run cannot show
them; the guest measurement stays the property attachment, plus the end-to-end run in
[tests/drm-composition-path.md](tests/drm-composition-path.md): both arms reach the commit for all three
blend-mode entries; what is not yet measured on our arm is the push itself, because before the commit-path fix
the commit was refused at DP link training.

## The modifier check (recorded 2026-12-11, not changed)

Stock's `nv_drm_plane_format_mod_supported` (`nvidia-drm-crtc.c:1830-1836`) returns true for every modifier,
with the comment "All supported modifiers are compatible with all supported formats". Ours returns true for
`LINEAR` and otherwise only for the modifiers the plane advertises. The core reaches this after the format has
matched the plane's advertised format list (`drm_plane_has_format`, `/usr/src/linux-7.3.7-gentoo/drivers/gpu/drm/drm_plane.c:928`),
so the difference is observable: a format the plane lists with a modifier it does not advertise is accepted by
stock and refused by us.

It is not implemented as stock's stub, because the model's surface layer can only back single-plane linear
surfaces — accepting a modifier it cannot honor would report support the model does not have. Stock's rule is
true for its hardware because the nvkms layer can back every modifier it advertises. Left as recorded; the
probe does not measure it yet.

## VESA fallback modes: recorded, left as is by the user (2026-12-11)

When no EDID is present stock builds the mode list from `VesaModesTable[]` (`nvkms-modepool.c:574`, 36
entries), which is open-tree data, so the table itself is implementable in principle. What is not is the gate:
`ValidateModeIndexVesa` passes each entry through `ValidateMode`, which uses the EDID range tables and the
netlist usage bounds the model has no source for. The model uses the core's `drm_add_modes_noedid` fallback
instead. Left as recorded by the user's decision on 2026-12-11.

## Overlay planes are not implementable here

Stock creates one plane per layer per head except the primary layer (`nvidia-drm-crtc.c:3501-3517`), so the
count comes from `pResInfo->numLayers[head]`, which is netlist data (`SetHDRLayerCaps` builds it from the
window caps, `nvkms-evo3.c:5615-5630`). The model has one window per head (`win = head`) and no
layer → window mapping, so an overlay plane would have no window to program; it would also need window
scaling, which the model does not do (it writes `SET_SIZE`, `CROPPED_SIZE_IN` and `SIZE_OUT` from the
framebuffer size). The plane count stays 12 vs 8, and the overlay branch of `nv_rs_plane_comp_modes` has
no plane to apply to.


## It cannot move the FB region numbers

`nvidia-rs-drm` issues no RM control call at all (`nvidia_rs_drm.c` contains no control call), and the FB
region rows are built at memory-manager init from the WPR layout before any DRM client exists. The DRM
warning is a separate parity item; it does not explain the 40,960 KiB carveout split or the FECS alignment.
