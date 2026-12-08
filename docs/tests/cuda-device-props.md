# CUDA device properties and `cudaMemGetInfo` (`cuda-device-props.c`)

**Source:** [`cuda-device-props.c`](cuda-device-props.c) — device attributes as the CUDA runtime reports
them, plus a cublasLt heuristic on a realistic problem size (1024x1024).

**Verifies:** that the driver-side facts a CUDA app reads at startup are right on `nvidia_rs`, and it is
where the `cudaMemGetInfo` zero first showed up.

**How to run:**
```sh
gcc -O1 -I/opt/cuda/include -L/opt/cuda/lib64 docs/tests/cuda-device-props.c \
    -lcublasLt -lcudart -lcuda -o tmp/cuda-device-props && ./tmp/cuda-device-props
```

**Measured (2026-12-08, oldbox, RTX A6000, ours loaded):** attributes and the heuristic are correct;
`cudaMemGetInfo` reports 0.

```text
cudaSetDevice: 0
cudaMemGetInfo: 0 total=0 MiB free=0 MiB
cuMemGetInfo_v2 (same process): 0 total=0 MiB free=0 MiB
cc=8.6 SMs=84 clock=1800 MHz memclock=8001 MHz bus=384 bit L2=6144 KiB
threads/block=1024 regs/block=65536 mapHost=1 managed=1 pageable=1 pageableHostPageTables=0
hostRegister=1 hostPointerForRegisteredMem=1
heuristic 1024x1024: status=0 returned=8
  hit 0: state=0 workspace=512 waves=1.143
  hit 1: state=0 workspace=512 waves=0.762
  hit 2: state=0 workspace=0 waves=0.381
  hit 3: state=0 workspace=0 waves=0.508
  hit 4: state=0 workspace=1024 waves=1.524
  hit 5: state=0 workspace=0 waves=0.762
  hit 6: state=0 workspace=0 waves=1.016
  hit 7: state=0 workspace=8388608 waves=8.127
```

## The `cudaMemGetInfo` zero (open)

`cudaMemGetInfo(free, total)` returns status 0 with both values 0. The same process, same primary
context, calling libcuda's `cuMemGetInfo` directly also gives 0. Without libcudart in the process, the
driver API answers normally:

| Context | `cuMemGetInfo` result |
|---|---|
| `cuCtxCreate` (libcuda only) | rc 0, free 46,817,869,824, total 47,763,357,696 |
| `cuDevicePrimaryCtxRetain` + `cuCtxSetCurrent` (libcuda only) | rc 0, free 47,092,596,736, total 47,763,357,696 |
| primary context created by `cudaSetDevice` (libcudart present) | rc 0, free 0, total 0 |

The FB numbers behind these are right, and they are what libcuda uses when libcudart is not in the
process: the memory query asks for `{HEAP_FREE 0x16, HEAP_RECLAIMABLE 0x44, HEAP_SIZE 0x9, FB_TAX 0x10}`
and our driver answers `0x2bdbc00`, `0`, `0x2c7bac0`, `0` KiB. Those times 1024 are exactly the numbers
libcuda returns in a libcudart-free process — `0x2bdbc00 × 1024 = 47,092,596,736` (free) and
`0x2c7bac0 × 1024 = 47,763,357,696` (total). The entry list is 8-byte entries, so `paramsSize` 1028 =
`4 + 128 × 8`; the dumper's offsets are the wire layout. So the zero is not an FB-entry answer.

Two further measurements narrow it:

- Order matters within one process. Driver API first (no context yet) → status 3; after libcudart's first
  call creates the primary context, libcudart answers 0/0 and the driver API in the same process then
  answers status 0 with 0/0, although the FB query right before each call is answered with the same
  nonzero values. So libcudart's first call changes libcuda's own device state, not the FB answer.
- A real cgroup limit does not change the answer: `systemd-run --user --scope -p MemoryMax=1G` gives the
  same 0/0, so the zero is not libcudart reading `memory.max`.

`libcudart`'s `cudaMemGetInfo` forwards to a libcuda function pointer (`FUN_001153a0` in libcudart 13,
Ghidra), and its pseudocode has two branches, the second taken when a per-device flag
(`*(state + 0x108) + 0x78`) is nonzero and building the answer from device-state accessors instead of the
FB values. Stock's golden `cuda-basic` workload never queries `0x3d0f` — it is the libcuda-only path — so
the libcudart path has no golden and no status deviation to compare against.

This is not shown to be a driver divergence: the same binary has to be run against the stock 620.85.02
modules to say so. Ghidra cannot analyze `libcuda.so.620.85.02` here — it exceeds
`REA_GHIDRA_STARTUP_TIMEOUT_MS` (330000) on that binary — so the libcuda side is unverified.
