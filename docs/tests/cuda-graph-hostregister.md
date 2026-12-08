# CUDA feature check on the loaded driver (`cuda-graph-hostregister.py`)

**Source:** [`cuda-graph-hostregister.py`](cuda-graph-hostregister.py) — driver-API feature path the Strata
engine uses: `cuInit`, `cuDeviceGet`, `cuCtxCreate`, `cuMemAlloc`, `cuMemHostRegister` PORTABLE, stream
capture → graph instantiate → graph launch, async copy round trip, and the cublasLt setup calls.

**Verifies:** that these work on `nvidia_rs`, so a CUDA app failure cannot be blamed on them.

**How to run:** `python3 docs/tests/cuda-graph-hostregister.py`

**Measured (2026-12-08, oldbox, RTX A6000, ours loaded):** all steps status 0, `roundtrip_match True`.
The only failing step is `cublasLtMatmul: 7`, and that is this harness, not the driver: ctypes passes the
matrix pointers as host buffers, and `cublasLtMatmul` requires device pointers for `A`/`B`/`C`/`D`, so
`CUBLAS_STATUS_INVALID_VALUE` is the correct answer. The header-correct version of the same call is
[cublaslt-matmul.c](cublaslt-matmul.c), which returns 0 and computes correctly.

```text
cuInit: 0
cuDeviceGet: 0
cuCtxCreate: 0
cuStreamCreate: 0
cuMemAlloc: 0
cuMemHostRegister_PORTABLE: 0
cuStreamBeginCapture: 0
capture_node_async_copy: 0
cuStreamEndCapture: 0
cuGraphInstantiate: 0
cuGraphLaunch: 0
cuStreamSynchronize: 0
cuMemcpyDtoHAsync: 0
cuStreamSynchronize: 0
roundtrip_match True
cublasLtCreate: 0
cublasLtMatmulDescCreate: 0
layoutA: 0
layoutB: 0
layoutC: 0
prefCreate: 0
algoHeuristic: 0
heuristic_returned 1
cublasLtMatmul: 7
fails: ['cublasLtMatmul']
```
