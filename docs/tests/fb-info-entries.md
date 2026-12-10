# FB_GET_INFO_V2 entry list (`0x20801303`)

**Source:** [`fb-info-entries.c`](fb-info-entries.c) — the entry-list dumper. The replay gate compares
control status only, so an extra or shorter query is invisible there; this dumper shows the indices the
client asked for, which the capture shim cannot (its probe record holds only the NVOS54 top struct).

**Verifies:** which `FB_GET_INFO_V2` queries `nvidia-smi -q`'s memory sections issue, so that an extra
step can be attributed to a specific NVML function.

**How to run:**
```sh
gcc -shared -fPIC -O1 -o tmp/dump_fb_entries.so docs/tests/fb-info-entries.c -ldl
LD_PRELOAD=$(pwd)/tmp/dump_fb_entries.so timeout 60 nvidia-smi -q
LD_PRELOAD=$(pwd)/tmp/dump_fb_entries.so timeout 90 ./tmp/cuda-device-props
```

The dumper prints every control id it sees, and for `0x3d0f` (memacct impl) it prints the value too.

**Measured (2026-12-08, oldbox, RTX A6000, ours loaded):** three queries, all status 0.

```text
count 3: 0x16 HEAP_FREE 0x2c1d400, 0x8 0x2cfd000, 0x9 0x2c7bac0   -> memory usage section
count 2: 0x5 BAR1_SIZE 0x4000000, 0x1d BAR1_AVAIL_SIZE 0x3fffe00  -> BAR1 usage section
count 2: 0x34 PROTECTED_MEM_SIZE_FREE_KB 0x0, 0x33 TOTAL 0x0      -> Conf Compute section
```

Values are in KiB, so BAR1 total is 64 GiB, as `lspci` shows for region 1. Stock's capture of the same
probe has two queries, so one of these three is ours' extra step. NVML is the same binary on both sides and
its query sites use fixed entry sets (libnvidia-ml 620.85.02: `FUN_00235340` asks `{0x16, 0x8, 0x9}`,
`FUN_002351f0` asks `{0x5, 0x1d}`, `FUN_00236e80` asks `{0x34, 0x33}`), and stock's two query pins are
`{0x16, 0x8, 0x9}` and `{0x34, 0x33}`, so the extra step is ours' **BAR1** query, not the Conf Compute one.

`nvmlDeviceGetBAR1MemoryInfo` reaches `FUN_002351f0` only when `FUN_001a7450()` is false; that guard is
`FUN_001a6e00(&DAT_0177dc80) == 1`, a global NVML state, and when it is true NVML returns
`NVML_ERROR_NOT_SUPPORTED` (3) without any ioctl. Stock printed the BAR1 section with values, so its state
was not 1, yet no query was issued, so stock answered that section from a cached read. The state is on
NVML's side and the capture cannot show which input set it, so this is not closed: closing it needs a
capture that records the payloads NVML reads, on both sides, which needs the stock modules loaded again.

## The same dumper on the CUDA runtime path

Run it against [cuda-device-props.c](cuda-device-props.md)'s binary to see the controls the CUDA runtime
issues. Measured 2026-12-08, oldbox, ours loaded:

```text
control 0x3d0f size 4 status 0
  memacct impl 2          -> NV0000_CTRL_CMD_OS_UNIX_MEMACCT_IMPL_OS, matches stock
FB_GET_INFO_V2 count 4 status 0
  [0] index 0x16 data 0x2bdbc00   heap free, KiB
  [1] index 0x44 data 0x0          reclaimable
  [2] index 0x9  data 0x2c7bac0   heap size, KiB
  [3] index 0x10 data 0x0          FB tax
cudaMemGetInfo: 0 total=0 MiB free=0 MiB
```

The FB values are nonzero and consistent with stock's `nvidia-smi -q` for this GPU, so the zero in
[cuda-device-props.md](cuda-device-props.md) is not an FB-entry answer. `libcudart.so.13` forwards
`cudaMemGetInfo` to a libcuda function pointer (`FUN_001153a0`), and its pseudocode has two branches: the
plain path calls the pointer with the caller's arguments, the other builds the answer from device-state
vtable calls when a per-device flag (`*(state + 0x108) + 0x78`) is nonzero. Which input sets that flag is
not established, and `libcuda.so.620.85.02` cannot be analyzed here (Ghidra exceeds
`REA_GHIDRA_STARTUP_TIMEOUT_MS`). Settling it needs the same binary run against the stock 620.85.02
modules, i.e. a driver swap.
## Re-measured 2026-12-10: the two heap entries follow stock's rule

The model answers `HEAP_SIZE` (`0x9`) as `pmaGetTotalMemory` and `HEAP_FREE` (`0x16`) as
`memmgrGetHeapFreeBytes` = that total minus the PMA allocations (`kern_mem_sys_ctrl.c`, `mem_mgr.c`).
The kernel-side video block is stock's CPU-RM internal heap, which is not a PMA region, so it never counts
as an allocation: with nothing allocated by a client, `Used` (= `HEAP_SIZE - HEAP_FREE`, what `nvidia-smi -q`
prints) reads 0 on both sides, and `Reserved` = `Total - HEAP_SIZE`.

Measured in the guests, KiB:

| entry | ours | stock |
|---|---|---|
| `0x16` HEAP_FREE | 0x2c7bac0 | 0x2c70d40 |
| `0x8` RAM_SIZE | 0x2cfd000 | 0x2cfd000 |
| `0x9` HEAP_SIZE | 0x2c7bac0 | 0x2c70d40 |

`nvidia-smi -q` for ours now prints Total 46068, Reserved 518, Used 0, Free 45551 MiB. `Used` is 0 on both
arms, so the only remaining FB difference is the reservation itself.

The term list, checked against the closed driver for GA102 and measured 2026-12-10 through
`NV2080_CTRL_CMD_FB_STATS_GET` (`0x2080132f`) — that control does read the reserved-block log, so the earlier
claim here that no userspace read exists is refuted ([fb-stats.md](fb-stats.md)):

- attribute buffer `memmgrGetGrHeapReservationSize_b2b553` returns 0, and the term is skipped for a GSP
  client that is not a vGPU plugin anyway (measured 0);
- USERD `memmgrGetUserdReservedFbSpace_GM107` = 0x200000 (measured 2,048 KiB), runlist entries
  `memmgrGetRunlistEntriesReservedFbSpace_GM107` = 0x70000 (measured 448 KiB), UVM
  `memmgrCalcReservedFbSpaceForUVM_GM107` = +1 MiB (no log entry: it is the gap between the logged sum
  140,968 KiB and the 141,992 KiB that rounds to the measured 142,016 KiB heap);
- max context `memmgrGetMaxContextSize_GA100` -> `_TU102` = 32 MiB (PMA) + 7 MiB (CeUtils) = 39 MiB
  (measured 39,936 KiB);
- small page PTE 91,292 KiB + big page PTE 5,708 KiB = 97,000 KiB (measured), with the big page 64 KiB:
  `kgmmuGetMaxBigPageSize_GM107` returns `defaultBigPageSize`, which the 620 HAL table sets to 64 KiB for GA102
  and AD102 (`g_kern_gmmu_nvoc.c:214`); the 128 KiB branch needs the per-address-space registry key. These are
  computed on stock's usable row (46,741,504 KiB), not on the model's;
- MMU fault buffers 0 (measured; both address spaces resolve to sysmem without confidential compute), fault
  method buffers 0 (`kfifoCalcTotalSizeOfFaultMethodBuffers_GV100` zeroes the term unless the buffer's instance
  location is VID, and GSP-RM owns them for a GSP client);
- access map 512 KiB (measured): `kgraphicsDoesUcodeSupportPrivAccessMap` is true on this card, so the term
  applies, and `pGpu->userRegisterAccessMapSize` is 512 KiB. The model now carries it as an input
  (`PRIV_ACCESS_MAP`); the 4090 path passes 0 because AD10x ucode support is not measured.

Every term matches. What is left is the region table: stock's `fbUsableMemSize` is 46,741,504 KiB, 41,152 KiB
less than the row the model decodes, and the PTE term for that row is 88 KiB smaller, which rounds to 64 KiB.
Of the 41,152 KiB, 192 KiB is the reserved window `memmgrStateInitReservedMemory_GM107` (`mem_mgr_gm107.c:961`)
subtracts from `fbUsableMemSize` and books as a region — the measured tag-2 region, now `RESERVED_WINDOW` in the
model. The other 40,960 KiB is the carveout row (stock's tag-1 region is 197,632 KiB, the model's row is 156,672
KiB) and stays **unattributed**; see [fb-region-info.md](fb-region-info.md) for the code read and for the REA attempt that shows the row builder is only in the GSP-RM firmware, with no RISC-V lane to read it. With the window the
reported heap difference is 40,896 KiB.

The region table the rule consumes is in [fb-region-info.md](fb-region-info.md).
`cargo test fb_heap` pins it: `a6000_region_table_reserves_only_the_row_with_reserved_zero` checks the
region sum, the term sum, and the gap.
