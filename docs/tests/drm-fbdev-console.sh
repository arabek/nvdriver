#!/bin/sh
# DRM fbdev-console parity run: does our module create the framebuffer device that stock's default
# module parameter creates, and does the console reach the commit path through it?
# Both arms run only inside a disposable QEMU/KVM guest with the card passed through vfio-pci.
# Run from the project root. The guest mounts the repo read-write as /repo, so a decompressed
# module staged in tmp/drm-measure can be insmod'ed from /repo/tmp/drm-measure (busybox insmod
# cannot read the host's .ko.gz through the 9p share).

mkdir -p tmp/drm-measure
rm -f tmp/drm-measure/*.ko

K=/usr/lib/modules/7.3.7-gentoo

stage() {
    [ -f "$1" ] && gunzip -c "$1" > "tmp/drm-measure/$2"
}
stage "$K/kernel/drivers/gpu/drm/ttm/ttm.ko.gz"               ttm.ko
stage "$K/kernel/drivers/gpu/drm/drm_ttm_helper.ko.gz"        drm_ttm_helper.ko
stage "$K/kernel/drivers/gpu/drm/display/drm_display_helper.ko.gz" drm_display_helper.ko
stage "$K/kernel/drivers/media/cec/core/cec.ko.gz"            cec.ko
stage "$K/kernel/drivers/platform/wmi/wmi.ko.gz"              wmi.ko
stage "$K/kernel/drivers/acpi/video.ko.gz"                    video.ko
stage "$K/video/nvidia-modeset.ko.gz"                         nvidia-modeset.ko
stage "$K/video/nvidia-drm.ko.gz"                             stock-nvidia-drm.ko

build() {
    line="true"
    for m in $1; do
        [ -s "tmp/drm-measure/$m" ] && line="$line; insmod /repo/tmp/drm-measure/$m"
    done
    echo "$line"
}

# fbdev is stock's default (nv_drm_fbdev_module_param = true, nvidia-drm-os-interface.c:46), so the
# stock arm needs no parameter. Our module defaults to 0, so it is passed explicitly here: this run
# measures the path, not the default.
OURS="$(build 'ttm.ko drm_ttm_helper.ko')"
OURS="$OURS; insmod /repo/kernel-open/nvidia_rs_modeset.ko; insmod /repo/kernel-open/nvidia_rs_drm.ko fbdev=1"
OURS="$OURS; echo ARM_OURS_FBDEV:; cat /proc/fb; dmesg | grep -iE 'fbcon|frame buffer|fbdev'"
sudo -n python3 tools/vm/run_vfio_guest.py --driver rust --timeout 140 \
  --modparams 'ga10x_gsp_rm=620 compat_chardev_major=1' --cmd "$OURS"

STOCK="$(build 'cec.ko wmi.ko video.ko ttm.ko drm_ttm_helper.ko drm_display_helper.ko nvidia-modeset.ko stock-nvidia-drm.ko')"
STOCK="$STOCK; echo ARM_STOCK_FBDEV:; cat /proc/fb; dmesg | grep -iE 'fbcon|frame buffer|fbdev'"
sudo -n python3 tools/vm/run_vfio_guest.py --driver stock --timeout 140 --cmd "$STOCK"
