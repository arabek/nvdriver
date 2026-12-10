#!/bin/sh
# DRM plane-property parity run: does the alpha/blend-mode check fire on each arm?
# Both arms run only inside a disposable QEMU/KVM guest with the card passed through vfio-pci.
# Run from the project root. The guest mounts the repo read-write as /repo, so a decompressed
# module staged in tmp/drm-measure can be insmod'ed from /repo/tmp/drm-measure (busybox insmod
# cannot read the host's .ko.gz through the 9p share).

mkdir -p tmp/drm-measure
K=/usr/lib/modules/7.3.7-gentoo
gunzip -c "$K/kernel/drivers/gpu/drm/ttm/ttm.ko.gz"                > tmp/drm-measure/ttm.ko
gunzip -c "$K/kernel/drivers/gpu/drm/drm_ttm_helper.ko.gz"         > tmp/drm-measure/drm_ttm_helper.ko
gunzip -c "$K/kernel/drivers/acpi/video.ko.gz"                     > tmp/drm-measure/video.ko
gunzip -c "$K/video/nvidia-modeset.ko.gz"                          > tmp/drm-measure/nvidia-modeset.ko
gunzip -c "$K/video/nvidia-drm.ko.gz"                              > tmp/drm-measure/stock-nvidia-drm.ko

# Arm 1 - our module. nvidia_rs.ko is loaded by the harness; the DRM module needs its
# modeset/KAPI module and the fbdev-ttm helper symbol.
sudo -n python3 tools/vm/run_vfio_guest.py --driver rust --timeout 140 \
  --modparams 'ga10x_gsp_rm=620 compat_chardev_major=1' \
  --cmd 'insmod /repo/tmp/drm-measure/ttm.ko; insmod /repo/tmp/drm-measure/drm_ttm_helper.ko; insmod /repo/kernel-open/nvidia_rs_modeset.ko; insmod /repo/kernel-open/nvidia_rs_drm.ko; sleep 2; echo ARM_OURS_DMESG:; dmesg | grep -iE "blend mode|PLANE:" | head -20; lsmod | grep nvidia_rs_drm'

# Arm 2 - stock's module. nvidia.ko is loaded by the harness; nvidia-drm needs nvidia-modeset,
# the ttm helpers, and the DRM display-helper symbols.
sudo -n python3 tools/vm/run_vfio_guest.py --driver stock --timeout 140 \
  --cmd 'insmod /repo/tmp/drm-measure/video.ko; insmod /repo/tmp/drm-measure/ttm.ko; insmod /repo/tmp/drm-measure/drm_ttm_helper.ko; insmod /repo/tmp/drm-measure/nvidia-modeset.ko; insmod /repo/tmp/drm-measure/stock-nvidia-drm.ko; sleep 2; echo ARM_STOCK_DMESG:; dmesg | grep -iE "blend mode|PLANE:|Unknown symbol|can.t insert" | head -20; lsmod | grep -E "nvidia_drm|nvidia_modeset|ttm"'
