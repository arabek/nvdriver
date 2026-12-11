#!/bin/sh
# DRM vblank-cadence run: does the vblank source advance the DRM vblank count, and how fast, on both arms?
# Both arms run only inside a disposable QEMU/KVM guest with the card passed through vfio-pci.
# Run from the project root. The guest mounts the repo read-write as /repo, so a decompressed
# module staged in tmp/drm-measure can be insmod'ed from /repo/tmp/drm-measure (busybox insmod
# cannot read the host's .ko.gz through the 9p share).

mkdir -p tmp/drm-measure
rm -f tmp/drm-measure/*.ko

gcc -static -D__user= -I/usr/src/linux/include/uapi -o tmp/drm-measure/drm-vblank-cadence \
    docs/tests/drm-vblank-cadence.c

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

OURS="$(build 'ttm.ko drm_ttm_helper.ko')"
OURS="$OURS; insmod /repo/kernel-open/nvidia_rs_modeset.ko; insmod /repo/kernel-open/nvidia_rs_drm.ko vblank=1"
OURS="$OURS; echo ARM_OURS_VBLANK_CADENCE:; /repo/tmp/drm-measure/drm-vblank-cadence /dev/dri/card0"
OURS="$OURS; echo '--- dmesg after the calls ---'; dmesg | grep -iE 'vblank|WARNING'"
sudo -n python3 tools/vm/run_vfio_guest.py --driver rust --timeout 140 \
  --modparams 'ga10x_gsp_rm=620 compat_chardev_major=1' --cmd "$OURS"

STOCK="$(build 'cec.ko wmi.ko video.ko ttm.ko drm_ttm_helper.ko drm_display_helper.ko nvidia-modeset.ko')"
STOCK="$STOCK; insmod /repo/tmp/drm-measure/stock-nvidia-drm.ko vblank=1"
STOCK="$STOCK; echo ARM_STOCK_VBLANK_CADENCE:; /repo/tmp/drm-measure/drm-vblank-cadence /dev/dri/card0"
STOCK="$STOCK; echo '--- dmesg after the calls ---'; dmesg | grep -iE 'vblank|WARNING'"
sudo -n python3 tools/vm/run_vfio_guest.py --driver stock --timeout 140 --cmd "$STOCK"
