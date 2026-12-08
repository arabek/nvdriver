# cublasLt matmul on the loaded driver (`cublaslt-matmul.c`)

**Source:** [`cublaslt-matmul.c`](cublaslt-matmul.c) — the header-correct cublasLt path: descriptors,
layouts, preference, heuristic, one matmul, readback.

**Verifies:** that a correctly marshalled `cublasLtMatmul` (16 args, device pointers for `A`/`B`/`C`/`D`,
device workspace, stream 0) runs and computes on `nvidia_rs`. It is the control for the earlier ctypes
crash: that crash was a 15-arg call, so libcuda dereferenced the garbage stream value.

**How to run:**
```sh
gcc -O1 -I/opt/cuda/include -L/opt/cuda/lib64 docs/tests/cublaslt-matmul.c \
    -lcublasLt -lcudart -o tmp/cublaslt-matmul && ./tmp/cublaslt-matmul
```

**Measured (2026-12-08, oldbox, RTX A6000, ours loaded):** every step status 0, `C[0] = 64.000000` for a
64x64 all-ones product, exit 0.

```text
cudaMemGetInfo: 0 total=0 MiB free=0 MiB
cublasLtCreate: 0
MatmulDescCreate: 0
layoutA: 0
layoutB: 0
layoutC: 0
cudaMalloc A: 0
cudaMalloc B: 0
cudaMalloc C: 0
memcpy H2D A: 0
memcpy H2D B: 0
cudaMalloc ws: 0
preferenceCreate: 0
algoHeuristic: 0 (returned 0)
algoCheck hit0: 0 (workspace 0)
cublasLtMatmul: 0
after matmul, last CUDA error: 0
C[0] = 64.000000 (expect 64)
```

Two harness facts this test had to get right, both of which produced crashes before they were fixed:

- Writing through a `cudaMalloc` pointer from host code is not valid in the CUDA model, so the input
  matrices are filled in host memory and copied with `cudaMemcpy`. The first version of this test filled
  `A[i]` directly and faulted at the device pointer (`dmesg`: `segfault at 10014e00000 ... error 6`).
- The workspace must be device-accessible. With a `malloc()` workspace `cublasLtMatmul` returns
  `CUBLAS_STATUS_INVALID_VALUE` (7); with `cudaMalloc` it returns 0.
