# DRM plane properties — both arms in the guests

Source: [drm-plane-properties.sh](drm-plane-properties.sh)

## What it verifies

Whether the DRM core's alpha/blend-mode check (`validate_blend_mode_for_alpha_formats`,
`/usr/src/linux/drivers/gpu/drm/drm_mode_config.c:873`, run for every plane at `drm_dev_register`) fires for
our module's planes, and whether stock's DRM module reaches that check on this kernel build.

Expected from the source: our module warns for every plane, because it exposes alpha formats and creates no
plane property. Stock's cursor plane should not warn (evo3's cursor caps hold both premult and non-premult
variants, so stock creates the property); stock's primary plane gets no property (the KAPI hard-codes the
primary layer to `OPAQUE`), so it would warn only if its format mask holds an alpha format.

## Measured 2026-12-11 (oldbox, kernel 7.3.7-gentoo build #8, `0000:0e:00.0`)

**Arm 1 — `nvidia_rs_drm` (guest, model arm): the check fires on all 8 planes.**

```
[    3.675945][  T182] nvidia_rs 0000:01:00.0: [drm] [PLANE:35:plane-0] pixel format with alpha exposed but blend mode not setup. Please fix.
... PLANE:37, 40, 42, 45, 47, 50, 52 (same line, 8 planes = 4 heads x primary + cursor)
[    3.679273][    T1] [drm] Initialized nvidia-drm 1.0.0 for 0000:01:00.0 on minor 0
[    3.679282][  T182] nvidia_rs_drm: registered DRM device (name=nvidia-drm gpu_id=0x100 heads=4 conns=8 modeset=1 fbdev=0)
```

The cursor planes warn too, which is the part stock does not: stock creates the blend mode property for the
cursor plane, our module creates none. Log: `reports/vfio-guest-0000_0e_00_0-rust.log`.

**Arm 2 — stock `nvidia-drm`: the module never reaches the check on this build, so it cannot warn.**

```
video: Unknown symbol wmi_evaluate_method (err -2)
nvidia_modeset: Unknown symbol acpi_video_register_backlight (err -2)
nvidia_modeset: Unknown symbol __acpi_video_get_backlight_type (err -2)
nvidia_drm: Unknown symbol drm_hdcp_update_content_protection (err -2)
nvidia_drm: Unknown symbol drm_connector_attach_content_protection_property (err -2)
nvidia_drm: Unknown symbol nvKmsKapiGetFunctionsTable (err -2)
insmod: can't insert '/repo/tmp/drm-measure/stock-nvidia-drm.ko': unknown symbol in module, or unknown parameter
```

`drm_mode_config_validate` returns early when `DRIVER_MODESET` is not set and is only called at
`drm_dev_register`, so stock's plane setup never runs here. Stock's silence in dmesg is explained by its DRM
module not loading on build #8, not by stock setting up the blend mode property.

## Blocked

To measure stock's plane configuration the kernel would need `CONFIG_ACPI_WMI` (for `video.ko`) and the DRM
display helper actually installed — `/proc/config.gz` says `CONFIG_DRM_DISPLAY_HELPER=m` but the installed tree
has no `drm_display_helper.ko`. Rebuilding is the user's decision; nothing here was changed.

Prediction to verify when a build allows it: stock warns on its primary planes and stays silent on its cursor
planes. Our module warns on both, because it creates no property at all.
