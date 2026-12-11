#!/bin/sh
# DRM plane-property parity run: does the alpha/blend-mode check fire on each arm, and which
# property instances does each plane have attached?
# Both arms run only inside a disposable QEMU/KVM guest with the card passed through vfio-pci.
# Run from the project root. The guest mounts the repo read-write as /repo, so a decompressed
# module staged in tmp/drm-measure can be insmod'ed from /repo/tmp/drm-measure (busybox insmod
# cannot read the host's .ko.gz through the 9p share).

mkdir -p tmp/drm-measure
K=/usr/lib/modules/7.3.7-gentoo
gunzip -c "$K/kernel/drivers/gpu/drm/ttm/ttm.ko.gz"                > tmp/drm-measure/ttm.ko
gunzip -c "$K/kernel/drivers/gpu/drm/drm_ttm_helper.ko.gz"         > tmp/drm-measure/drm_ttm_helper.ko
gunzip -c "$K/kernel/drivers/gpu/drm/drm_display_helper.ko.gz"     > tmp/drm-measure/drm_display_helper.ko
gunzip -c "$K/kernel/drivers/acpi/cec.ko.gz"                       > tmp/drm-measure/cec.ko
gunzip -c "$K/kernel/drivers/acpi/wmi.ko.gz"                       > tmp/drm-measure/wmi.ko
gunzip -c "$K/kernel/drivers/acpi/video.ko.gz"                     > tmp/drm-measure/video.ko
gunzip -c "$K/video/nvidia-modeset.ko.gz"                          > tmp/drm-measure/nvidia-modeset.ko
gunzip -c "$K/video/nvidia-drm.ko.gz"                              > tmp/drm-measure/stock-nvidia-drm.ko

gcc -static -D__user= -I/usr/src/linux/include/uapi -o tmp/drm-measure/drm-plane-probe \
    docs/tests/drm-plane-probe.c

# Arm 1 - our module. nvidia_rs.ko is loaded by the harness; the DRM module needs its
# modeset/KAPI module and the fbdev-ttm helper symbol.
sudo -n python3 tools/vm/run_vfio_guest.py --driver rust --timeout 140 \
  --modparams 'ga10x_gsp_rm=620 compat_chardev_major=1' \
  --cmd 'insmod /repo/tmp/drm-measure/ttm.ko; insmod /repo/tmp/drm-measure/drm_ttm_helper.ko; insmod /repo/kernel-open/nvidia_rs_modeset.ko; insmod /repo/kernel-open/nvidia_rs_drm.ko; echo ARM_OURS_PLANE_PROBE:; dmesg | grep -iE "blend mode|PLANE:"; /repo/tmp/drm-measure/drm-plane-probe /dev/dri/card0'

# Arm 2 - stock's module. nvidia.ko is loaded by the harness; nvidia-drm needs nvidia-modeset,
# the ttm and display helpers, and cec/wmi/video for nvidia-modeset's ACPI symbols. Order matters:
# wmi needs cec, video needs wmi, nvidia-modeset needs video, nvidia-drm needs the display helper.
sudo -n python3 tools/vm/run_vfio_guest.py --driver stock --timeout 140 \
  --cmd 'insmod /repo/tmp/drm-measure/cec.ko; insmod /repo/tmp/drm-measure/wmi.ko; insmod /repo/tmp/drm-measure/video.ko; insmod /repo/tmp/drm-measure/ttm.ko; insmod /repo/tmp/drm-measure/drm_ttm_helper.ko; insmod /repo/tmp/drm-measure/drm_display_helper.ko; insmod /repo/tmp/drm-measure/nvidia-modeset.ko; insmod /repo/tmp/drm-measure/stock-nvidia-drm.ko; echo ARM_STOCK_PLANE_PROBE:; dmesg | grep -iE "blend mode|PLANE:"; /repo/tmp/drm-measure/drm-plane-probe /dev/dri/card0'

# The probe tests only alpha, pixel blend mode and rotation. Testing every property against every
# plane panics the stock guest: an attached core property on a primary plane with no crtc/fb reaches
# nvEvoComputeWindowScalingTapsC5 -> nvAssignScalerTaps, which divides by the zero surface size.
# See the crash record in drm-plane-properties.md.
