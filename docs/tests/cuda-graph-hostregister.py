#!/usr/bin/env python3
"""CUDA features the Strata engine's CUDA path uses: stream capture into a graph, graph
launch, portable host registration, stream-ordered async copy, and a cublasLt matmul.

Run against the loaded driver (nvidia_rs or stock) with no GPU work beyond these calls.
Each step prints its CUDA status; the script exits 0 only when every step is 0.
"""
import ctypes
import sys

CUDA = ctypes.CDLL("libcuda.so.1")
LT = ctypes.CDLL("libcublasLt.so.13")

SIGS = {
    "cuInit": ([ctypes.c_uint], ctypes.c_int),
    "cuDeviceGet": ([ctypes.POINTER(ctypes.c_int), ctypes.c_int], ctypes.c_int),
    "cuCtxCreate_v2": ([ctypes.POINTER(ctypes.c_void_p), ctypes.c_uint, ctypes.c_int], ctypes.c_int),
    "cuMemAlloc_v2": ([ctypes.POINTER(ctypes.c_uint64), ctypes.c_size_t], ctypes.c_int),
    "cuMemHostRegister_v2": ([ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint], ctypes.c_int),
    "cuMemHostUnregister": ([ctypes.c_void_p], ctypes.c_int),
    "cuStreamCreate": ([ctypes.POINTER(ctypes.c_void_p), ctypes.c_uint], ctypes.c_int),
    "cuStreamBeginCapture_v2": ([ctypes.c_void_p, ctypes.c_int], ctypes.c_int),
    "cuStreamEndCapture": ([ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)], ctypes.c_int),
    "cuGraphInstantiateWithFlags": ([ctypes.POINTER(ctypes.c_void_p), ctypes.c_void_p, ctypes.c_ulonglong], ctypes.c_int),
    "cuGraphLaunch": ([ctypes.c_void_p, ctypes.c_void_p], ctypes.c_int),
    "cuGraphDestroy": ([ctypes.c_void_p], ctypes.c_int),
    "cuMemcpyHtoDAsync_v2": ([ctypes.c_uint64, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p], ctypes.c_int),
    "cuMemcpyDtoHAsync_v2": ([ctypes.c_void_p, ctypes.c_uint64, ctypes.c_size_t, ctypes.c_void_p], ctypes.c_int),
    "cuStreamSynchronize": ([ctypes.c_void_p], ctypes.c_int),
    "cuCtxDestroy_v2": ([ctypes.c_void_p], ctypes.c_int),
}
for name, (argtypes, restype) in SIGS.items():
    fn = getattr(CUDA, name)
    fn.argtypes = argtypes
    fn.restype = restype

fails = []


def step(name, rc):
    print(f"{name}: {rc}", flush=True)
    if rc != 0:
        fails.append(name)


def main():
    dev = ctypes.c_int()
    ctx = ctypes.c_void_p()
    stream = ctypes.c_void_p()
    graph = ctypes.c_void_p()
    gexec = ctypes.c_void_p()

    step("cuInit", CUDA.cuInit(0))
    step("cuDeviceGet", CUDA.cuDeviceGet(ctypes.byref(dev), 0))
    step("cuCtxCreate", CUDA.cuCtxCreate_v2(ctypes.byref(ctx), 0, dev))
    step("cuStreamCreate", CUDA.cuStreamCreate(ctypes.byref(stream), 0))

    devbuf = ctypes.c_uint64()
    step("cuMemAlloc", CUDA.cuMemAlloc_v2(ctypes.byref(devbuf), 4096))

    # portable host registration (Strata: "cudaHostRegister PORTABLE ok")
    host = ctypes.create_string_buffer(4096)
    step("cuMemHostRegister_PORTABLE", CUDA.cuMemHostRegister_v2(host, 4096, 1))

    # capture -> graph -> launch
    step("cuStreamBeginCapture", CUDA.cuStreamBeginCapture_v2(stream, 1))
    step("capture_node_async_copy", CUDA.cuMemcpyHtoDAsync_v2(devbuf, host, 4096, stream))
    step("cuStreamEndCapture", CUDA.cuStreamEndCapture(stream, ctypes.byref(graph)))
    step("cuGraphInstantiate", CUDA.cuGraphInstantiateWithFlags(ctypes.byref(gexec), graph, 0))
    step("cuGraphLaunch", CUDA.cuGraphLaunch(gexec, stream))
    step("cuStreamSynchronize", CUDA.cuStreamSynchronize(stream))
    CUDA.cuGraphDestroy(graph)

    # stream-ordered copy back and compare
    out = ctypes.create_string_buffer(4096)
    step("cuMemcpyDtoHAsync", CUDA.cuMemcpyDtoHAsync_v2(out, devbuf, 4096, stream))
    step("cuStreamSynchronize", CUDA.cuStreamSynchronize(stream))
    print("roundtrip_match", out.raw == host.raw, flush=True)
    if out.raw != host.raw:
        fails.append("roundtrip")

    # cublasLt matmul (Strata warms the BF16/FP16 GEMM libraries)
    SIG = {
        "cublasLtCreate": ([ctypes.POINTER(ctypes.c_void_p)], ctypes.c_int),
        "cublasLtMatmulDescCreate": ([ctypes.POINTER(ctypes.c_void_p), ctypes.c_int, ctypes.c_int], ctypes.c_int),
        "cublasLtMatrixLayoutCreate": ([ctypes.POINTER(ctypes.c_void_p), ctypes.c_int, ctypes.c_uint64, ctypes.c_uint64, ctypes.c_int64], ctypes.c_int),
        "cublasLtMatmulPreferenceCreate": ([ctypes.POINTER(ctypes.c_void_p)], ctypes.c_int),
        "cublasLtMatmulPreferenceSetAttribute": ([ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t], ctypes.c_int),
        "cublasLtMatmulAlgoGetHeuristic": ([ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_char), ctypes.POINTER(ctypes.c_int)], ctypes.c_int),
        # cublasLtMatmul takes 16 args: the last is the stream. A 15-arg ctypes call makes the
        # stream a garbage value and libcuda dereferences it.
        "cublasLtMatmul": ([ctypes.c_void_p] * 14 + [ctypes.c_size_t, ctypes.c_void_p], ctypes.c_int),
    }
    for name, (argtypes, restype) in SIG.items():
        fn = getattr(LT, name)
        fn.argtypes = argtypes
        fn.restype = restype

    lthandle = ctypes.c_void_p()
    step("cublasLtCreate", LT.cublasLtCreate(ctypes.byref(lthandle)))
    desc = ctypes.c_void_p()
    # CUBLAS_COMPUTE_32F = 68, CUDA_R_32F = 0
    step("cublasLtMatmulDescCreate", LT.cublasLtMatmulDescCreate(ctypes.byref(desc), 68, 0))
    layA = ctypes.c_void_p()
    layB = ctypes.c_void_p()
    layC = ctypes.c_void_p()
    step("layoutA", LT.cublasLtMatrixLayoutCreate(ctypes.byref(layA), 0, 64, 64, 64))
    step("layoutB", LT.cublasLtMatrixLayoutCreate(ctypes.byref(layB), 0, 64, 64, 64))
    step("layoutC", LT.cublasLtMatrixLayoutCreate(ctypes.byref(layC), 0, 64, 64, 64))
    a = ctypes.create_string_buffer(64 * 64 * 4)
    b = ctypes.create_string_buffer(64 * 64 * 4)
    c = ctypes.create_string_buffer(64 * 64 * 4)
    alpha = ctypes.c_float(1.0)
    beta = ctypes.c_float(0.0)
    # take an algo from the heuristic first, so cublasLt is not asked to pick one itself
    pref = ctypes.c_void_p()
    step("prefCreate", LT.cublasLtMatmulPreferenceCreate(ctypes.byref(pref)))
    wsz = ctypes.c_size_t(1 << 20)
    LT.cublasLtMatmulPreferenceSetAttribute(pref, 0, ctypes.byref(wsz), ctypes.c_size_t(8))
    algo = ctypes.create_string_buffer(128)
    returned = ctypes.c_int(0)
    step("algoHeuristic", LT.cublasLtMatmulAlgoGetHeuristic(lthandle, desc, layA, layB, layC, layC,
                                                            pref, 1, algo, ctypes.byref(returned)))
    print("heuristic_returned", returned.value, flush=True)
    # a real workspace, so the call is the normal shape a CUDA app uses
    ws = ctypes.create_string_buffer(1 << 20)
    rc = LT.cublasLtMatmul(lthandle, desc, ctypes.byref(alpha),
                           ctypes.cast(a, ctypes.c_void_p), layA,
                           ctypes.cast(b, ctypes.c_void_p), layB,
                           ctypes.byref(beta),
                           ctypes.cast(c, ctypes.c_void_p), layC,
                           ctypes.cast(c, ctypes.c_void_p), layC,
                           algo, ctypes.cast(ws, ctypes.c_void_p), ctypes.c_size_t(1 << 20), stream)
    step("cublasLtMatmul", rc)

    CUDA.cuMemHostUnregister(host)
    CUDA.cuCtxDestroy_v2(ctx)
    print("fails:", fails or "none", flush=True)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
