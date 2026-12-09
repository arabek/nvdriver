#!/usr/bin/env python3
# libcuda-only memory-info path: no libcudart in the process. Compare against the same
# path on the other driver (see docs/tests/meminfo-ab.md).
import ctypes

cuda = ctypes.CDLL("libcuda.so.1")


def q(tag):
    f = ctypes.c_size_t(0)
    t = ctypes.c_size_t(0)
    rc = cuda.cuMemGetInfo_v2(ctypes.byref(f), ctypes.byref(t))
    print("RESULT", tag, rc, f.value, t.value, flush=True)


cuda.cuInit(0)
dev = ctypes.c_int()
cuda.cuDeviceGet(ctypes.byref(dev), 0)
ctx = ctypes.c_void_p()
print("RESULT primary retain", cuda.cuDevicePrimaryCtxRetain(ctypes.byref(ctx), dev.value), flush=True)
print("RESULT set current", cuda.cuCtxSetCurrent(ctx), flush=True)
q("libcuda-only")
