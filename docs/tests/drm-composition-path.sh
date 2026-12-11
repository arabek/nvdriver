#!/bin/sh
# Composition-path run: does a commit that carries a blend-mode value reach the driver's atomic check
# and the flush path? Runs only inside a disposable QEMU/KVM guest with the card passed through
# vfio-pci. Run from the project root.
#
# Arm 1 only: the point is our module's path. Stock's attachment map is measured by
# drm-plane-properties.sh, and a stock commit that reaches the scaler taps is recorded as crashing there.

mkdir -p tmp/drm-measure
rm -f tmp/drm-measure/*.ko
K=/usr/lib/modules/7.3.7-gentoo

stage() {
    [ -f "$1" ] && gunzip -c "$1" > "tmp/drm-measure/$2"
}
stage "$K/kernel/drivers/gpu/drm/ttm/ttm.ko.gz"        ttm.ko
stage "$K/kernel/drivers/gpu/drm/drm_ttm_helper.ko.gz" drm_ttm_helper.ko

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
sudo -n python3 tools/vm/run_vfio_guest.py --driver rust --timeout 140 \
  --modparams 'ga10x_gsp_rm=620 compat_chardev_major=1' --cmd "$OURS"
