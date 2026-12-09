#!/bin/sh
# Reads one driver's per-channel GR context-buffer table with a kernel-privilege RM client.
#
#   NV_RS_CAPTURE_BDF=0000:0e:00.0 sh tools/gr_ctx_measure.sh                       # stock side
#   NV_RS_CAPTURE_BDF=0000:0e:00.0 GR_CTX_SIDE=model sh tools/gr_ctx_measure.sh      # nvidia_rs side
#
# 0x20801219 answers 0x1b to a root user process on both drivers (docs/tests/gr-ctx-buffers.md), so
# the table can only be read through the kernel RM entry point. This script:
#   1. health-checks and builds docs/tests/gr-ctx-kernel-measure.c against the running kernel;
#   2. swaps the one named GPU to the stock modules (stock side only, the approved A/B swap);
#   3. runs docs/tests/gr-ctx-buffers.py in the background so its client, subdevice and channel stay
#      alive, takes that process's handles from its output, and insmods the module with them plus the
#      address of nvidia_get_rm_ops from /proc/kallsyms;
#   4. prints the module's table from dmesg, unloads it, stops the test process;
#   5. on the stock side, restores nvidia_rs (NV_RS_RELOAD_ARGS) and re-binds the nodes.
# Nodes for the stock modules are made in a private mount namespace, as in tmp/ab_stock_uvm.sh.
# Nothing here resets the GPU or reboots. A command that times out is a stop signal.
set -u
cd "$(dirname "$0")/.." || exit 2
BDF=${NV_RS_CAPTURE_BDF:-}
case "$BDF" in
[0-9a-f][0-9a-f][0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f].[0-7]) ;;
*) echo "refusing: set NV_RS_CAPTURE_BDF=<lowercase domain:bus:dev.fn> (the one GPU this leg may touch)"; exit 2 ;;
esac
RELOAD_ARGS=${NV_RS_RELOAD_ARGS:-ga10x_gsp_rm=620.85.02 gsp_route_trace=Y NVreg_EnableStreamMemOPs=1}
BUILD=/lib/modules/$(uname -r)/build
WORK=tmp/gr-ctx-kernel-measure
OUT=captures/gr-ctx-kernel-measure.stdout
SIDE=${GR_CTX_SIDE:-stock}
VERSION=${GR_CTX_VERSION:-}

if [ -z "${GR_CTX_IN_NS:-}" ]; then
    # dev_health refuses a host where the stock module is resident, so when the stock side is already
    # registered the health check and the swap are skipped: nothing is mixed, the read runs on the driver
    # that is already owning the card.
    if [ -d /sys/bus/pci/drivers/nvidia ]; then
        echo "stock nvidia is already registered; health check and swap skipped"
    else
        sh tools/dev_health.sh pre || exit 1
    fi
    if [ "$SIDE" = stock ]; then
        VERSION=620.85.02
        if [ ! -d /sys/bus/pci/drivers/nvidia ]; then
            sh tools/ioctl_capture/capture_stock.sh swap || exit 1
        fi
        # The stock UVM module is not autoloaded here (its install rule is /bin/false), so load it.
        if [ ! -e /sys/module/nvidia_uvm ]; then
            inst="/lib/modules/$(uname -r)/video/nvidia-uvm.ko.gz"
            zcat "$inst" > "$WORK/nvidia_uvm.ko" 2>/dev/null || cp "$inst" "$WORK/nvidia_uvm.ko"
            timeout 120 sudo insmod "$WORK/nvidia_uvm.ko" || exit 1
        fi
    else
        # nvidia_rs must be loaded with the profile, and nv_rs_modeset_get_rm_ops only accepts the
        # 580.x ABI branch, so the version string the module reports is 580.178.04.
        VERSION=580.178.04
        [ -e /sys/module/nvidia_rs ] || { echo "refusing: nvidia_rs is not loaded"; exit 1; }
        [ -e /sys/module/nvidia_rs_modeset_bridge ] || {
            timeout 120 sudo insmod kernel-open/modeset_bridge/nvidia_rs_modeset_bridge.ko || exit 1; }
    fi
    [ -d "$BUILD" ] || { echo "refusing: kernel build tree $BUILD is missing"; exit 2; }
    mkdir -p "$WORK"
    cp docs/tests/gr-ctx-kernel-measure.c "$WORK/gr_ctx_measure.c"
    printf 'obj-m += gr_ctx_measure.o\n' > "$WORK/Kbuild"
    make -C "$BUILD" M="$PWD/$WORK" modules || exit 1
    sudo env GR_CTX_IN_NS=1 GR_CTX_SIDE="$SIDE" GR_CTX_VERSION="$VERSION" NV_RS_CAPTURE_BDF="$BDF" \
        NV_RS_RELOAD_ARGS="$RELOAD_ARGS" unshare -m sh "$0"
    exit $?
fi

if [ "$SIDE" = stock ]; then
    # Stock nodes in this namespace only.
    umount /dev/nvidia-uvm 2>/dev/null || true
    major=$(grep ' nvidia-uvm$' /proc/devices | cut -d' ' -f1)
    [ -n "$major" ] || { echo "nvidia-uvm is not in /proc/devices"; exit 1; }
   n /proc/devices"; exit 1; }
    rm -f /dev/nvidia-uvm
    mknod /dev/nvidia-uvm c "$major" 0 && chmod 666 /dev/nvidia-uvm || { echo "mknod failed"; exit 1; }
    nvidia-modprobe -c=0 -u >/dev/null 2>&1 || true
else
    # nvidia_rs side: the standard nodes are bind mounts of nvidia_rs's misc nodes.
    [ -c /dev/nvidia-uvm ] || {
        echo "refusing: /dev/nvidia-uvm is not nvidia_rs's node (sh tools/bind_dev_nodes.sh --bind)"; exit 1; }
fi
ls -l /dev/nvidia0 /dev/nvidiactl /dev/nvidia-uvm

mkdir -p captures/.build
gcc -shared -fPIC -O1 -pthread -o captures/.build/nv_ioctl_capture.so tools/ioctl_capture/nv_ioctl_capture.c -ldl || exit 1

: > "$OUT"
GR_MEASURE_HOLD=120 NV_CAPTURE_OUT="$PWD/captures/gr-ctx-kernel-measure.jsonl" \
    LD_PRELOAD="$PWD/captures/.build/nv_ioctl_capture.so" \
    timeout -k 5 150 python3 docs/tests/gr-ctx-buffers.py > "$OUT" 2>&1 &
test_pid=$!

line=""
for i in $(seq 1 30); do
    line=$(grep -m1 'RESULT channel client=' "$OUT" || true)
    [ -n "$line" ] && break
    kill -0 "$test_pid" 2>/dev/null || break
    sleep 1
done
[ -n "$line" ] || { echo "the test process did not report its handles:"; cat "$OUT"; kill "$test_pid" 2>/dev/null; exit 1; }

client=$(echo "$line" | sed -n 's/.*client=0x\([0-9a-f]*\).*/\1/p')
subdevice=$(echo "$line" | sed -n 's/.*subdevice=0x\([0-9a-f]*\).*/\1/p')
channel=$(echo "$line" | sed -n 's/.*channel=0x\([0-9a-f]*\).*/\1/p')
addr=$(grep -m1 'nvidia_get_rm_ops' /proc/kallsyms | awk '{print $1}')
[ -n "$addr" ] || { echo "nvidia_get_rm_ops is not in /proc/kallsyms"; kill "$test_pid" 2>/dev/null; exit 1; }
echo "handles: client=0x$client subdevice=0x$subdevice channel=0x$channel ops=0x$addr"
echo "side: $SIDE version: $VERSION"

insmod "$WORK/gr_ctx_measure.ko" ops_addr=0x$addr client=0x$client subdevice=0x$subdevice \
    channel=0x$channel version="$VERSION" || {
    kill "$test_pid" 2>/dev/null; exit 1; }
dmesg | grep -E 'kernel client|ENTRY ' | tail -70
timeout 60 rmmod gr_ctx_measure || exit 1
kill "$test_pid" 2>/dev/null
wait "$test_pid" 2>/dev/null

if [ -z "${GR_CTX_KEEP:-}" ] && [ "$SIDE" = stock ]; then
    sync
    for m in nvidia_uvm nvidia; do
        [ -e "/sys/module/$m" ] || continue
        timeout 120 rmmod "$m" || exit 1
    done
    rm -f /dev/nvidia-uvm /dev/nvidia-uvm-tools /dev/nvidiactl
    for n in /dev/nvidia[0-9]*; do
        [ -e "$n" ] || [ -L "$n" ] || continue
        rm -f "$n"
    done
    NV_RS_DEV_RELOAD_BDF=$BDF sh tools/dev_reload.sh $RELOAD_ARGS || exit 1
    sh tools/bind_dev_nodes.sh --bind || exit 1
    sh tools/dev_health.sh post || exit 1
fi
