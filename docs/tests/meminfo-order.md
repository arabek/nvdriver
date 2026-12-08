# Driver API before and after libcudart's first call (`meminfo-order.c`)

**Source:** [`meminfo-order.c`](meminfo-order.c) — calls libcuda's `cuMemGetInfo`, then libcudart's
`cudaMemGetInfo`, then libcuda again, in one process.

**Verifies:** whether the `cudaMemGetInfo` zero comes from a cgroup limit libcudart reads, or from libcuda
state changed by libcudart's first call.

**How to run:**
```sh
gcc -O1 -I/opt/cuda/include -L/opt/cuda/lib64 docs/tests/meminfo-order.c -lcudart -lcuda -o tmp/meminfo-order
./tmp/meminfo-order
timeout 90 systemd-run --user --scope -p MemoryMax=1G ./tmp/meminfo-order
```

**Measured (2026-12-08, oldbox, RTX A6000, ours loaded):**

```text
A driver-API only, before any cudart call: cuMemGetInfo 3 free=0 total=0
B cudaMemGetInfo: 0 free=0 total=0
C driver API again: 0 free=0 total=0
D cudaDeviceGetAttribute(clock): 0 value=-1
E driver API again: 0 free=0 total=0
```

The same five lines print unchanged inside the `MemoryMax=1G` scope, so the zero is not libcudart reading
`memory.max`. Status 3 at `A` is the no-current-context error; the process is the same as in
[cuda-device-props.md](cuda-device-props.md), where the driver API answers normally when libcudart is not
linked at all. So libcudart's first call changes libcuda's device state while the FB query answers stay
the same.
