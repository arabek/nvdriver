#!/bin/sh
# DRM plane-property parity run: does the alpha/blend-mode check fire on each arm, and which
# property instances does each plane have attached?
# Both arms run only inside a disposable QEMU/KVM guest with the card passed through vfio-pci.
# Run from the project root. The guest mounts the repo read-write as /repo, so a decompressed
# module staged in tmp/drm-measure can be insmod'ed from /repo/tmp/drm-measure (busybox insmod
# cannot read the host's .ko.gz through the 9p share).

mkdir -p tmp/drm-measure
rm -f tmp/drm-measure/*.ko

# The guest runs /repo/tmp/drm-measure/drm-plane-probe, so the probe has to be compiled from
# the source in this run: a stale binary measures the name list it was built with.
gcc -static -D__user= -I/usr/src/linux/include/uapi -o tmp/drm-measure/drm-plane-probe \
    docs/tests/drm-plane-probe.c
K=/usr/lib/modules/7.3.7-gentoo

# Stage a module only when the kernel actually builds it as a module, at the path the kernel
# installs it to. On kernel build #8 cec, wmi and the DRM display helper are modules at
# drivers/media/cec/core, drivers/platform/wmi and drivers/gpu/drm/display, not drivers/acpi;
# a run that gunzip'd the wrong path produced empty .ko files and the stock arm failed on
# unknown symbols. Built-in code needs no staging - its symbols are in the guest kernel image.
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

# The command is written verbatim into the guest's busybox init, so it has to be plain insmod
# calls joined by '; ' - a trailing ';' before the next command is a syntax error there.
build() {
    line="true"
    for m in $1; do
        [ -s "tmp/drm-measure/$m" ] && line="$line; insmod /repo/tmp/drm-measure/$m"
    done
    echo "$line"
}

# Arm 1 - our module. nvidia_rs.ko is loaded by the harness; the DRM module needs its
# modeset/KAPI module and the fbdev-ttm helper symbol.
OURS="$(build 'ttm.ko drm_ttm_helper.ko')"
OURS="$OURS; insmod /repo/kernel-open/nvidia_rs_modeset.ko; insmod /repo/kernel-open/nvidia_rs_drm.ko"
OURS="$OURS; echo ARM_OURS_PLANE_PROBE:; dmesg | grep -iE 'blend mode|PLANE:'"
OURS="$OURS; /repo/tmp/drm-measure/drm-plane-probe /dev/dri/card0"
sudo -n python3 tools/vm/run_vfio_guest.py --driver rust --timeout 140 \
  --modparams 'ga10x_gsp_rm=620 compat_chardev_major=1' --cmd "$OURS"

# Arm 2 - stock's module. nvidia.ko is loaded by the harness; nvidia-drm needs nvidia-modeset,
# the ttm and display helpers, and cec/wmi/video for nvidia-modeset's ACPI symbols. Order matters:
# wmi needs cec, video needs wmi, nvidia-modeset needs video, nvidia-drm needs the display helper.
STOCK="$(build 'cec.ko wmi.ko video.ko ttm.ko drm_ttm_helper.ko drm_display_helper.ko nvidia-modeset.ko stock-nvidia-drm.ko')"
STOCK="$STOCK; echo ARM_STOCK_PLANE_PROBE:; dmesg | grep -iE 'blend mode|PLANE:'"
STOCK="$STOCK; /repo/tmp/drm-measure/drm-plane-probe /dev/dri/card0"
sudo -n python3 tools/vm/run_vfio_guest.py --driver stock --timeout 140 --cmd "$STOCK"

# The probe tests only alpha, pixel blend mode and rotation. Testing every property against every
# plane panics the stock guest: an attached core property on a primary plane with no crtc/fb reaches
# nvEvoComputeWindowScalingTapsC5 -> nvAssignScalerTaps, which divides by the zero surface size.
# See the crash record in drm-plane-properties.md.
