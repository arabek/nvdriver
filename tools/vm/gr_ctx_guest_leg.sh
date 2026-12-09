#!/bin/busybox sh
# Reads the per-channel GR context-buffer table inside the guest, from the kernel RM entry point.
#
# Run through tools/vm/gr_ctx_measure_guest.sh, which builds the module against the running kernel
# and passes this file to the guest as its command. The guest mounts the repo read-write, so the
# module and the shim are read from /repo; nothing here touches the host's modules.
#
# 0x20801219 is kernel-privileged, so the table is only readable from a module: docs/tests/gr-ctx-buffers.py
# makes the client, subdevice and channel and stays alive (GR_MEASURE_HOLD) while this script insmods
# docs/tests/gr-ctx-kernel-measure.c's module with that process's handles.
#
# The RM entry symbol differs by side: stock exports nvidia_get_rm_ops, nvidia_rs deliberately does not
# use that name (src/nvidia/kernel/modeset_ffi.rs:6) and exports nv_rs_modeset_get_rm_ops. Both take the
# ops struct as the single argument and read the caller's version_string from it, so the module's call
# shape is the same for both; the version each accepts is not.
set -u
SIDE=${GR_CTX_SIDE:-stock}
if [ "$SIDE" = stock ]; then
    sym=nvidia_get_rm_ops
    version=620.85.02
else
    sym=nv_rs_modeset_get_rm_ops
    version=580.178.04
fi

out=/repo/captures/gr-ctx-guest.stdout
cap=/repo/captures/gr-ctx-guest.jsonl
: > "$cap"

GR_MEASURE_HOLD=${GR_CTX_HOLD:-60} NV_CAPTURE_OUT="$cap" \
    LD_PRELOAD=/repo/captures/.build/nv_ioctl_capture.so \
    python3 /repo/docs/tests/gr-ctx-buffers.py > "$out" 2>&1 &
pid=$!

line=""
i=0
while [ "$i" -lt 30 ]; do
    line=$(grep -m1 'RESULT channel client=' "$out" || true)
    [ -n "$line" ] && break
    kill -0 "$pid" 2>/dev/null || break
    sleep 1
    i=$((i + 1))
done
[ -n "$line" ] || { echo "NV_RS_GRCTX_FAIL the test process did not report its handles"; cat "$out"; exit 1; }

set -- "$line"
client=$(echo "$line" | awk '{gsub(/client=0x/, ""); print $3}')
subdevice=$(echo "$line" | awk '{gsub(/subdevice=0x/, ""); print $4}')
channel=$(echo "$line" | awk '{gsub(/channel=0x/, ""); print $5}')
addr=$(grep -m1 "$sym" /proc/kallsyms | awk '{print $1}')
[ -n "$addr" ] || { echo "NV_RS_GRCTX_FAIL $sym is not in /proc/kallsyms"; kill "$pid" 2>/dev/null; exit 1; }

echo "NV_RS_GRCTX side=$SIDE handles client=0x$client subdevice=0x$subdevice channel=0x$channel ops=0x$addr version=$version"

if ! insmod /repo/tmp/gr-ctx-kernel-measure/gr_ctx_measure.ko ops_addr=0x$addr \
        client=0x$client subdevice=0x$subdevice channel=0x$channel version=$version; then
    echo "NV_RS_GRCTX_FAIL insmod"
    kill "$pid" 2>/dev/null
    exit 1
fi

echo "NV_RS_GRCTX_TABLE"
dmesg | grep -E 'kernel client|ENTRY ' | tail -80
kill "$pid" 2>/dev/null
# Wait for the process to actually exit before returning. Its client close is what drops the driver
# module's refcount, and the guest's clean-unload check runs right after this script returns, so a
# still-running process makes the unload fail with EBUSY (measured: refcount 29 at the script's exit,
# 0 two seconds later).
wait "$pid" 2>/dev/null
# Unload before the guest's own driver unload: the guest's clean-unload check unloads the
# driver modules, and a measurement module still holding the RM client makes that fail.
rmmod gr_ctx_measure 2>/dev/null || true
