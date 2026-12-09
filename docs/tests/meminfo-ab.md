# CUDA memory-info A/B: the same process path on both drivers (`meminfo-ab.py`)

**Source:** [`meminfo-ab.py`](meminfo-ab.py) — libcuda-only path (no libcudart): `cuInit`, `cuDeviceGet`,
`cuDevicePrimaryCtxRetain`, `cuCtxSetCurrent`, then `cuMemGetInfo_v2`.

**Verifies:** whether the `cudaMemGetInfo` zero is a driver divergence or libcudart/libcuda behavior, by
running the same binary path on the stock 620.85.02 modules and on `nvidia_rs`.

**How to run:**
```sh
python3 docs/tests/meminfo-ab.py                                   # the loaded driver
sudo unshare -m sh tmp/ab_stock_uvm.sh                             # stock, in a private mount namespace
```
`tmp/ab_stock_uvm.sh` is needed because `/dev/nvidia-uvm` is a bind mount of `nvidia_rs`'s misc node: in a
private namespace it is replaced by the stock uvm node, so nothing global is changed.

**Measured (2026-12-09, oldbox, RTX A6000, kernel 7.3.7-gentoo):**

```text
stock 620.85.02 modules:
  primary retain 0
  set current 0
  cuMemGetInfo_v2 rc 0 free 47436660736 total 47717875712

nvidia_rs:
  primary retain 0
  set current 0
  cuMemGetInfo_v2 rc 0 free 47092596736 total 47763357696
```

Both answer `OK` with a nonzero size on this path, so the zero is not a driver divergence. The values
themselves differ (about 324 MiB free, 45 MiB total), which is the reserved-memory accounting, not the
capacity: ours `47092596736 = 0x2bdbc00 KiB × 1024` and `47763357696 = 0x2c7bac0 KiB × 1024` are exactly
the `FB_GET_INFO_V2` entries the driver answers.

And with libcudart in the process ([meminfo-order.c](meminfo-order.c)), **both drivers answer 0/0**:

```text
stock:   B cudaMemGetInfo: 0 free=0 total=0   C driver API again: 0 free=0 total=0
ours:    B cudaMemGetInfo: 0 free=0 total=0   C driver API again: 0 free=0 total=0
```

So the zero is not a driver divergence: the libcuda-only path reports the FB values on both drivers, and
the libcudart path reports 0/0 on both. `docs/tests/cuda-device-props.md` recorded it as open only
because the stock side had not been run; it is closed as app behavior.

## Payload comparison of the same call sequence

The replay gate compares statuses only, so a control that answers `OK` with different bytes passes. The
capture shim records the parameter block before and after the call (`pin` / `pout`), which makes the
payloads comparable:

```sh
sh tools/ioctl_capture/capture_stock.sh run meminfo-ab-stock -- python3 docs/tests/meminfo-ab.py
sh tools/ioctl_capture/capture_stock.sh run meminfo-ab-ours  -- python3 docs/tests/meminfo-ab.py
# then compare record by record: control id from in[16:24] (little-endian), pin/pout as hex
```

387 records each, 387 calls in the same order. One control id differs at seq 4 (`0xc1d0001c` vs
`0xc1d00007`): the record is three copies of the same handle, so it is a handle-allocation artifact, not
a divergence. 31 controls have identical input and a different answer; the ones that are not handle or
pointer artifacts:

| Control | Name | Stock | Ours |
|---|---|---|---|
| `0x27b` | `NV0000_CTRL_CMD_GPU_GET_MEMOP_ENABLE` | `1` | `0` — closed, see [memop-enable.md](memop-enable.md) |
| `0x801307` | `NV0080_CTRL_CMD_FB_GET_CAPS_V2` | byte 2 `0x12` | `0x1a` — ours sets `PLC_BUG_3046774` (`0x08`), stock's host field is false on GA102 |
| `0x20803002` | `NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS` | populated (`enabledLinkMask 0x0f`, `enabledLinks 0x02`) | all zero — closed, see [nvlink-status.md](nvlink-status.md) |
| `0x20801218` | `NV2080_CTRL_CMD_GR_GET_CTX_BUFFER_SIZE` | `000000000040f700` | `000000000050bb00` |
| `0x20802a0a` | `NV2080_CTRL_CMD_CE_GET_ALL_CAPS` | bytes 4 `e6`, 6 `ea` | `e2`, `e2` — closed: the sysmem bits follow the NVLink caps, not `!gmc()` |
| `0x20801823` | `NV2080_CTRL_CMD_BUS_GET_INFO_V2` | bytes 34 `30`, 41 `3d` | `32`, `4d` |
| `0xc36f0108` | `NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN` | differs by a constant `+6` | handle-allocation artifact |

The captures are `captures/meminfo-ab-stock.jsonl` and `captures/meminfo-ab-ours.jsonl`.

## Re-measured 2026-12-09 after the NVLink and CE fixes

Same stock capture, new ours capture (`captures/meminfo-ours-now.jsonl`, 387 records): **26 differing
control records** instead of 31 — `0xc36f0108` ×16 (handle artifact), `0x20801218` ×8,
`0x20801303` ×2. `0x20803002` and `0x20802a0a` now match, and `0x20801823` matches on both entries
(it was transient hardware state).

- `0x20802a0a`: ours now answers `e3 e3 e6 ea` for LCE0..3, identical to stock. The gate was wrong, not
  the caps: `kceGetCeFromNvlinkConfig` needs the global NVLink caps `SUPPORTED` + `SYSMEM_ACCESS`, and
  `kceGetSysmemRWLCEs` resolves to `..._GV100` for GA102, so LCE 2 is read and LCE 3 write.
- `0x20803002`: 0 differing fields on the field-by-field decode (was 78), because the kernel answers it
  from the state captured at attach instead of letting the firmware format it. See
  [nvlink-status.md](nvlink-status.md) and [../NVLINK_STATUS.md](../NVLINK_STATUS.md).

Still open: `0x20801218` (GR context buffer list) and `0x20801303` (client-VRAM heap accounting).
