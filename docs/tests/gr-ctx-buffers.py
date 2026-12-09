#!/usr/bin/env python3
"""GR context-buffer table for one graphics channel, read from either driver.

libcuda builds the client, device, subdevice, TSG and channel; a raw RM channel alloc needs a
GP FIFO mapped in the VA space, so the test lets libcuda make the channel and then reads that
channel with NV2080_CTRL_CMD_GR_GET_CTX_BUFFER_INFO (0x20801219) and the total with
NV2080_CTRL_CMD_GR_GET_CTX_BUFFER_SIZE (0x20801218). No workload calls 0x20801219, so this is
the only way to see the per-buffer size, alignment and page size each driver reports.

Run it through the capture shim, which records the handles libcuda allocates:

    sh tools/ioctl_capture/capture_stock.sh run gr-ctx-buffers -- python3 docs/tests/gr-ctx-buffers.py

The struct layouts are the 620.85.02 SDK ones (docs/tests/gr-ctx-buffers.md).
"""
import ctypes
import glob
import json
import os
import struct
import sys
import time

libc = ctypes.CDLL("libc.so.6")

ALLOC_IOCTL = 0xC030462B      # _IOWR('N', 0x2b, NVOS64_PARAMETERS), 48 bytes
CONTROL_IOCTL = 0xC020462A    # _IOWR('N', 0x2a, NVOS54_PARAMETERS), 32 bytes

ENTRY_SIZE = 80
E_ALIGN, E_SIZE, E_PAGECOUNT, E_PHYS, E_TYPE, E_AP, E_KIND, E_PAGESIZE, E_CONTIG = (
    0, 8, 24, 32, 40, 44, 48, 52, 56)
E_GLOBAL, E_LOCAL, E_DEVDESC, E_UUID = 57, 58, 59, 60
INFO_PARAMS_SIZE = 5136       # sizeof(NV2080_CTRL_GR_GET_CTX_BUFFER_INFO_PARAMS)
SIZE_PARAMS_SIZE = 16         # sizeof(NV2080_CTRL_GR_GET_CTX_BUFFER_SIZE_PARAMS)
APERTURE = {0: "UNKNOWN", 1: "SYSMEM", 2: "VIDMEM"}

capture = os.environ.get("NV_CAPTURE_OUT")
if not capture:
    print("RESULT needs NV_CAPTURE_OUT (run it through tools/ioctl_capture/capture_stock.sh)")
    sys.exit(2)

# The handles libcuda allocates come from the records the shim writes for this run, so
# remember where this run's records begin before libcuda starts.
start = os.path.getsize(capture) if os.path.exists(capture) else 0

cuda = ctypes.CDLL("libcuda.so.1")

# The GPU node is opened first: the GPU is attached to the process there.
gpu_fd = os.open("/dev/nvidia0", os.O_RDWR)
own_fd = os.open("/dev/nvidiactl", os.O_RDWR)

print("RESULT libcuda path", cuda.cuInit(0), flush=True)
dev = ctypes.c_int()
cuda.cuDeviceGet(ctypes.byref(dev), 0)
ctx = ctypes.c_void_p()
print("RESULT primary retain", cuda.cuDevicePrimaryCtxRetain(ctypes.byref(ctx), dev.value), flush=True)
print("RESULT set current", cuda.cuCtxSetCurrent(ctx), flush=True)

# The handles libcuda allocated, from the records the shim wrote for this process.
handles = {}
channel = None
with open(capture, "rb") as f:
    f.seek(start)
    for raw in f:
        try:
            r = json.loads(raw)
        except json.JSONDecodeError:
            continue  # the shim may still be flushing this record
        if r.get("nr") != "0x2b" or not r.get("in"):
            continue
        b = bytes.fromhex(r["in"])
        if len(b) < 16:
            continue
        client, parent, new, cls = (int.from_bytes(b[i:i + 4], "little") for i in (0, 4, 8, 12))
        handles[new] = cls
        if cls == 0xc56f and channel is None:
            channel = (client, parent, new)

if channel is None:
    print("RESULT no channel alloc recorded")
    sys.exit(1)

client, parent, channel_handle = channel
subdevice = next((h for h, c in handles.items() if c == 0x2080), None)
# libcuda's own control fd owns its client, so the control must go through that fd.
rm_fd = None
for pr in os.listdir("/proc/self/fd"):
    try:
        if os.readlink("/proc/self/fd/" + pr) == "/dev/nvidiactl" and int(pr) != own_fd:
            rm_fd = int(pr)
            break
    except OSError:
        pass
if rm_fd is None or subdevice is None:
    print("RESULT cannot find libcuda's client fd or subdevice handle")
    sys.exit(1)
print("RESULT channel client=0x%x subdevice=0x%x channel=0x%x parent class=0x%x fd=%d" % (
    client, subdevice, channel_handle, handles[parent], rm_fd), flush=True)

hold = int(os.environ.get("GR_MEASURE_HOLD", "0"))
if hold:
    # tools/gr_ctx_measure.sh reads these handles and runs the control from the kernel RM entry
    # point while this process is still alive, so the client, subdevice and channel still exist.
    time.sleep(hold)


class Os54(ctypes.Structure):
    _fields_ = [("hClient", ctypes.c_uint32), ("hObject", ctypes.c_uint32), ("cmd", ctypes.c_uint32),
                ("pad", ctypes.c_uint32), ("pParams", ctypes.c_void_p), ("paramsSize", ctypes.c_uint32),
                ("status", ctypes.c_uint32)]


def control(cmd, params, size, obj=None):
    # NVOS54 has a pad word between cmd and pParams; skipping it puts paramsSize where
    # pParams belongs and every control answers NV_ERR_INVALID_ARGUMENT (0x1f).
    io = Os54(client, obj if obj is not None else subdevice, cmd, 0, ctypes.addressof(params), size, 0)
    libc.ioctl(rm_fd, CONTROL_IOCTL, ctypes.byref(io))
    return io.status


def buf(size):
    return (ctypes.c_char * size)()


info = buf(INFO_PARAMS_SIZE)
struct.pack_into("<I", info, 0, client)
struct.pack_into("<I", info, 4, channel_handle)
# bufferCount is an input too: it is the max entries the caller allows, and
# kgrctxGetCtxBuffers returns INVALID_ARGUMENT when the walk reaches it.
struct.pack_into("<I", info, 8, INFO_PARAMS_SIZE // ENTRY_SIZE)
st = control(0x20801219, info, INFO_PARAMS_SIZE)
count = struct.unpack_from("<I", info, 8)[0]
print("RESULT control 0x20801219 status=0x%x count=%d" % (st, count), flush=True)

table = []
if st == 0:
    for i in range(count):
        base = 16 + i * ENTRY_SIZE
        row = dict(
            align=struct.unpack_from("<Q", info, base + E_ALIGN)[0],
            size=struct.unpack_from("<Q", info, base + E_SIZE)[0],
            pagecount=struct.unpack_from("<Q", info, base + E_PAGECOUNT)[0],
            phys=struct.unpack_from("<Q", info, base + E_PHYS)[0],
            type=struct.unpack_from("<I", info, base + E_TYPE)[0],
            ap=struct.unpack_from("<I", info, base + E_AP)[0],
            kind=struct.unpack_from("<I", info, base + E_KIND)[0],
            pagesize=struct.unpack_from("<Q", info, base + E_PAGESIZE)[0],
            contig=info[base + E_CONTIG],
            bglobal=info[base + E_GLOBAL],
            blocal=info[base + E_LOCAL],
            devdesc=info[base + E_DEVDESC],
        )
        table.append(row)
        print("ENTRY %2d type=%2d align=0x%x size=0x%x pagesize=0x%x pagecount=%d ap=%s kind=0x%x "
              "contig=%d global=%d local=%d devdesc=%d" % (
                  i, row["type"], row["align"], row["size"], row["pagesize"], row["pagecount"],
                  APERTURE.get(row["ap"], str(row["ap"])), row["kind"], row["contig"],
                  row["bglobal"], row["blocal"], row["devdesc"]), flush=True)

    # Stock's sum rule (subdeviceCtrlCmdKGrGetCtxBufferSize_IMPL): walking the table, an
    # alignment is added once when it differs from the previous buffer's, and each size is
    # added rounded up to its own alignment.
    total, prev = 0, 0
    for row in table:
        if prev != row["align"]:
            total += row["align"]
            prev = row["align"]
        total += ((row["size"] + row["align"] - 1) // row["align"]) * row["align"] if row["align"] else row["size"]
    print("RESULT rule total from table 0x%x (%d)" % (total, total), flush=True)

# The static table the global buffers are allocated from. The subdevice control 0x20800a32 is
# INTERNAL, which rmControlValidateClientPrivilegeAccess only allows from RM itself (flags
# 0x1c1c0), so it answers NOT_SUPPORTED (0x56) for a user client on both drivers. The device
# control NV0080_CTRL_CMD_FIFO_GET_ENGINE_CONTEXT_PROPERTIES (0x801707, flags 0x50148,
# NON_PRIVILEGED) is the user-readable form of the same table.
static = buf(1664)
st = control(0x20800a32, static, 1664)
print("RESULT static table 0x20800a32 status=0x%x" % st, flush=True)

device = next((h for h, c in handles.items() if c == 0x80), None)
fp = buf(12)
print("RESULT engine ctx properties device=0x%x" % device, flush=True)
for i in range(26):
    struct.pack_into("<I", fp, 0, i)
    st = control(0x801707, fp, 12, device)
    align, size = struct.unpack_from("<II", fp, 4)
    print("ENGINE %2d status=0x%x size=0x%x align=0x%x" % (i, st, size, align), flush=True)

sizep = buf(SIZE_PARAMS_SIZE)
struct.pack_into("<I", sizep, 0, channel_handle)
st = control(0x20801218, sizep, SIZE_PARAMS_SIZE)
total = struct.unpack_from("<Q", sizep, 8)[0]
print("RESULT control 0x20801218 status=0x%x total=0x%x (%d)" % (st, total, total), flush=True)
