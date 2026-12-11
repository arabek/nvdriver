#!/bin/sh
# Composition-path run: does a commit that carries a blend-mode value reach the driver's atomic check
# and the flush path? Runs only inside a disposable QEMU/KVM guest with the card passed through
# vfio-pci. Run from the project root.
#
# Both arms, so the same probe runs against each: arm 1 is our module, arm 2 stock. Stock's
# attachment map is measured by drm-plane-properties.sh; here the point is the commit path.
#
# Both runs pass --no-unload: the card is already on vfio-pci, so nothing on the host has to change,
# and the harness would otherwise refuse to run because nvidia_rs is loaded on the host (refcnt 1) and
# links /sys/module/nvidia_uvm to its own kobject, which the unload plan reads as a loaded module.

mkdir -p tmp/drm-measure
rm -f tmp/drm-measure/*.ko
K=/usr/lib/modules/7.3.7-gentoo

stage() {
    [ -f "$1" ] && gunzip -c "$1" > "tmp/drm-measure/$2"
}
stage "$K/kernel/drivers/gpu/drm/ttm/ttm.ko.gz"        ttm.ko
stage "$K/kernel/drivers/gpu/drm/drm_ttm_helper.ko.gz" drm_ttm_helper.ko
stage "$K/kernel/drivers/gpu/drm/display/drm_display_helper.ko.gz" drm_display_helper.ko
stage "$K/kernel/drivers/media/cec/core/cec.ko.gz"     cec.ko
stage "$K/kernel/drivers/platform/wmi/wmi.ko.gz"       wmi.ko
stage "$K/kernel/drivers/acpi/video.ko.gz"             video.ko

# Stock's own modules are not kernel modules: the 620.85.02 build against kernel build #8 lives in
# target/stock-580-kmods as raw .ko, so they are copied, not gunzip'd. Without these two the stock
# arm loads nvidia.ko only and the probe has no DRM device to open.
stage_raw() {
    [ -f "$1" ] && cp "$1" "tmp/drm-measure/$2"
}
stage_raw "target/stock-580-kmods/nvidia-modeset.ko"          nvidia-modeset.ko
stage_raw "target/stock-580-kmods/nvidia-drm.ko"              nvidia-drm.ko

# The guest command is written verbatim into the guest's busybox init, so it has to be plain insmod
# calls joined by '; ' - a trailing ';' before the next command is a syntax error there.
build() {
    line="true"
    for m in $1; do
        [ -s "tmp/drm-measure/$m" ] && line="$line; insmod /repo/tmp/drm-measure/$m"
    done
    echo "$line"
}

gcc -static -D__user= -I/usr/src/linux/include/uapi -o tmp/drm-measure/drm-composition-probe \
    docs/tests/drm-composition-probe.c

OURS="$(build 'ttm.ko drm_ttm_helper.ko')"
OURS="$OURS; insmod /repo/kernel-open/nvidia_rs_modeset.ko; insmod /repo/kernel-open/nvidia_rs_drm.ko"
OURS="$OURS; echo ARM_OURS_COMPOSITION_PATH:; /repo/tmp/drm-measure/drm-composition-probe /dev/dri/card0"
OURS="$OURS; echo '--- dmesg after the commits ---'; dmesg | tail -25"
# gsp_route_trace=1 so the run prints the GSP status for each memory registration: the composition
# path needs an fb, and the scanout allocation is where it stops (see the record).
sudo -n python3 tools/vm/run_vfio_guest.py --driver rust --timeout 140 --no-unload \
  --modparams 'ga10x_gsp_rm=620 compat_chardev_major=1 gsp_route_trace=1' --cmd "$OURS"

# Arm 2 - stock. The harness insmod'es nvidia.ko and nvidia-uvm.ko from target/stock-580-kmods, so this
# command loads only what nvidia-drm needs on top: the helpers, nvidia-modeset, nvidia-drm. Order
# matters - wmi needs cec, video needs wmi, nvidia-modeset needs video, nvidia-drm needs the display
# helper. The modules in target/stock-580-kmods are the 620.85.02 build against kernel build #8.
STOCK="$(build 'cec.ko wmi.ko video.ko ttm.ko drm_ttm_helper.ko drm_display_helper.ko nvidia-modeset.ko nvidia-drm.ko')"
STOCK="$STOCK; echo ARM_STOCK_COMPOSITION_PATH:; /repo/tmp/drm-measure/drm-composition-probe /dev/dri/card0"
STOCK="$STOCK; echo '--- dmesg after the commits ---'; dmesg | tail -25"
sudo -n python3 tools/vm/run_vfio_guest.py --driver stock --timeout 160 --no-unload --cmd "$STOCK"
