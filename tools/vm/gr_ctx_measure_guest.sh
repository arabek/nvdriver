#!/bin/sh
# Runs the GR context-buffer measurement inside a QEMU/KVM guest with the A6000 passed through.
#
#   NV_RS_CAPTURE_BDF=0000:0e:00.0 sh tools/vm/gr_ctx_measure_guest.sh stock
#   NV_RS_CAPTURE_BDF=0000:0e:00.0 sh tools/vm/gr_ctx_measure_guest.sh model
#
# This is the guest route of docs/tests/gr-ctx-kernel-measure.md: it does no module swap on the host,
# so the card stays on vfio-pci. It builds docs/tests/gr-ctx-kernel-measure.c against the running
# kernel, hands the guest tools/vm/gr_ctx_guest_leg.sh as its command, and prints the table the guest
# read from dmesg.
set -u
cd "$(dirname "$0")/../.." || exit 2
BDF=${NV_RS_CAPTURE_BDF:-0000:0e:00.0}
SIDE=${1:-model}
BUILD=/usr/lib/modules/$(uname -r)/build
WORK=tmp/gr-ctx-kernel-measure

case "$SIDE" in
    stock) driver=stock ;;
    model) driver=rust ;;
    *) echo "usage: sh tools/vm/gr_ctx_measure_guest.sh stock|model"; exit 2 ;;
esac

[ -d "$BUILD" ] || { echo "refusing: kernel build tree $BUILD is missing"; exit 2; }
mkdir -p "$WORK" captures/.build
cp docs/tests/gr-ctx-kernel-measure.c "$WORK/gr_ctx_measure.c"
printf 'obj-m += gr_ctx_measure.o\n' > "$WORK/Kbuild"
make -C "$BUILD" M="$PWD/$WORK" modules || exit 1

gcc -shared -fPIC -O1 -pthread -o captures/.build/nv_ioctl_capture.so \
    tools/ioctl_capture/nv_ioctl_capture.c -ldl || exit 1

params=""
[ "$driver" = rust ] && params="ga10x_gsp_rm=620"

# Boot mode: `NV_RS_GRCTX_EFI=1` boots the guest through OVMF instead of QEMU's direct loader, so the
# table can be compared across the two paths. The EFI guest needs a 64-bit PCI window big enough for the
# card's BAR1, which run_vfio_guest.py sizes from the BARs.
boot=""
[ "${NV_RS_GRCTX_EFI:-0}" = 1 ] && boot="--efi"

python3 tools/vm/run_vfio_guest.py --bdf "$BDF" --driver "$driver" --no-unload \
    ${params:+--modparams "$params"} ${boot:+$boot} \
    --cmd "GR_CTX_SIDE=$SIDE sh /repo/tools/vm/gr_ctx_guest_leg.sh" || exit 1

suffix=""
[ -n "$boot" ] && suffix="-efi"
# run_vfio_guest.py builds the log name from the BDF with both ':' and '.' replaced, so the
# translation has to cover both: `tr ':_' '__'` left the '.' and produced a path that does not exist.
log="reports/vfio-guest-$(echo "$BDF" | tr ':_.' '___')-${driver}${suffix}.log"
echo "NV_RS_GRCTX_LOG $log"
grep -E 'NV_RS_GRCTX|kernel client|ENTRY ' "$log" | head -100
