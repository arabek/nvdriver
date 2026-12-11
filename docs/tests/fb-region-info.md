# FB region table dumper (`0x20801320`, `fb-region-info.c`)

**Source:** [`fb-region-info.c`](fb-region-info.c) — allocates a client, device and subdevice through
`NV_ESC_RM_ALLOC` and reads `NV2080_CTRL_CMD_FB_GET_FB_REGION_INFO`. The region table decides the reported
heap (`pmaGetTotalMemory` = the usable regions minus the CPU-RM internal heap), so this shows the per-region
`reserved` and the region tag that the heap rule consumes.

**How to run:**
```sh
gcc -O1 -static docs/tests/fb-region-info.c -o tmp/fb-region-info
/repo/tmp/fb-region-info            # in a guest, through the harness --cmd
```

**Measured (2026-12-10, oldbox, RTX A6000, both arms):** the dumper does not reach the control on either side.

```text
stock guest:
  client status 0 (paramsSize 120)
  device params status 27 (paramsSize 56)     -> NV_ERR_INSUFFICIENT_PERMISSIONS
  device size 0 status 31 (paramsSize 0)      -> NV_ERR_INVALID_ARGUMENT
  control 0x20801320 status 87 params_size 904 -> NV_ERR_OBJECT_NOT_FOUND (the handle the failed alloc never made)

ours guest:
  client status 87                             -> NV_ERR_OBJECT_NOT_FOUND
```

The dumper's call shape is not NVML's: it passes `hRoot = hParent = hNew = 1` for the client. Stock
accepts that, and its rule is `rs_client.c:666`: a failing parent lookup is tolerated when `hParent` is 0 or
the client's own handle, because the client is its own parent. Ours refused any nonzero parent, which was a
divergence; `Server::alloc_client` now takes the same rule, and `cargo test a_root_client_accepts_its_own_handle_as_the_parent`
pins both sides (OK for `parent == handle`, `OBJECT_NOT_FOUND` for a parent that is neither 0 nor the client).
Measured 2026-12-10: that test passes (`1 passed; 0 failed`), and `static_info_for_ga10x_matches_the_580_parser`
now also pins `reserved` for the fixture region table (`0x2bd_0000`, not carved because its only usable row is
protected), which the 580 parser leaves 0.

**Re-run 2026-12-10 in ours' guest after the rule change** (`run_vfio_guest.py --driver rust --modparams
'ga10x_gsp_rm=620 compat_chardev_major=1' --cmd '/repo/tmp/fb-region-info'`): the client alloc now answers 0,
so the parent rule matches stock, and the dumper reaches the device alloc, which answers `0x40`
(`NV_ERR_INVALID_STATE`) from the attach lookup in `Bound::device` where stock answers `0x1B` for the same call.
(Corrected 2026-12-10: the earlier attribution to the GSP mirror route was wrong — `post_alloc`'s class-0x80
branch resolves the GPU from `node.classes.find(client, object)` (`gsp_route.rs:4444`), so `ensure_client` is
reached only after the model's own alloc has produced an entry.) The control still answers `0x57` on both sides because the device object was never
made, so the region table is still only readable from the model's decode below. The dumper's shape is not
NVML's, and NVML's device allocs succeed in the same guest, so this remains the dumper's call, not a control
answer: unattributed.

## Re-run 2026-12-10 with the device node open (both arms)

The dumper now opens `/dev/nvidia0` after the two failing shapes and allocs the device again on the same
client. Both arms answer 0 for that call, so the rule itself is not what diverges:

```text
stock guest: client 0 (120), device params 27 (0x1B), device size 0 31 (0x1F),
             open /dev/nvidia0 -> fd 4, device with node open 0, subdevice 0,
             control 0x20801320 status 0, region 0 0xb500000..0xb2784ffff (46,599,488 KiB)
ours guest:  client 0 (120), device params 64 (0x40), device size 0 31 (0x1F),
             open /dev/nvidia0 -> fd 4, device with node open 0, subdevice 0,
             control 0x20801320 status 0, region 0 0xb500000..0xb32b2ffff (46,782,656 KiB)
```

The `0x40` is then not the accessibility branch: the model attaches a GPU to the RM API GPU table only when a
file of that GPU's device node is opened (`GpuTable::open`, `src/nvidia/src/rmapi/system.rs:165`, which is a
documented departure from the original, whose device-node open runs the whole adapter initialization), so for
a caller that holds only the control file `attached_device(0)` and `attached_instance(0)` are both empty and
`device()` returns `INVALID_STATE` before its accessibility check. Stock attaches at probe, so its prologue
passes and the permission check is what answers. With the node open the model attaches, its check passes, and
the same call answers 0 on both sides.

Which status the model should answer for a control-file-only caller - `0x1B` like the original, or its own
`0x40` from the attach order - was a design choice, not a measurement, so nothing was changed at the time. Put
to the user on 2026-12-10, the answer was to match the original, and the checks are now ordered that way (the
section below).
The device alloc failure is attributed (2026-12-10, from the open 620.85.02 tree): `deviceConstruct_IMPL`
(`device.c:141-148`) returns `NV_ERR_INSUFFICIENT_PERMISSIONS` when the caller's `privLevel` is below
`RS_PRIV_LEVEL_KERNEL` and `osIsGpuAccessible(pGpu)` is false, and `osIsGpuAccessible` (`os.c:6465`) is
`nv_is_gpu_accessible` (`nv.c:6118`), which walks the calling process's descriptors for a file on `nvidia_fops`
whose `private_data` is that GPU's `nv_linux_state_t` — an open device node, not `/dev/nvidiactl`. The dumper
opens only `/dev/nvidiactl`, so `0x1B` is exactly this rule; NVML's device allocs succeed in the same guest
because NVML holds `/dev/nvidia0` open. The model has the same rule (`rmapi/system.rs:288` `accessible`, the
device alloc in `rmapi/gpu.rs`, and the C side `nv_rs_rmapi_match_gpu`/`nv_rs_rmapi_gpu_access` at
`kernel-open/nvidia/rmapi_node.c:5161-5183`, consulted only for `NV_ESC_RM_ALLOC` of class `0x80`
(`rmapi_node.c:5726`)), so the guest's `0x40` is not a missing rule: the model's own device alloc passed the
accessibility check in that run and the mirror route failed afterwards. What is not measured is the
`gpu_access` mask the dumper's fd produced in that run; a dumper that also opens `/dev/nvidia0`, or a run that
records the mask, would tell whether the mask was wrong or only the mirror path was.

The region table is therefore only readable from ours' own decode of the GSP static info, which the guest
prints at boot (`ga10x_gsp.rs`). Measured 2026-12-10 in ours' guest:

| row | base | limit | reserved | performance | tag | ISO | protected |
|---|---|---|---|---|---|---|---|
| 0 | 0 | 0xb4fffff | 0xb500000 | 0 | 0 | 0 | 0 |
| 1 | 0xb500000 | 0xb32b2ffff | 0 | 12 | 0 | 1 | 0 |
| 2 | 0xb32b30000 | 0xb35a8ffff | 0x2f60000 | 12 | 5 | 1 | 0 |
| 3 | 0xb35a90000 | 0xb35afffff | 0x70000 | 0 | 4 (GSP_RM_RESERVED) | 0 | 0 |
| 4 | 0xb35b00000 | 0xb3f3fffff | 0x9900000 | 0 | 1 (GSP_CARVEOUT) | 0 | 0 |

Rows 3 and 4 read performance 0: the guest log prints `performance << 32 | tag`, so the values 4 and 1 are the
tags, not the performance — an earlier version of this record read them as performance. Row 1 is the only row
with `reserved == 0`, so it is the whole of the static-info usable sum (0xb27630000 = 45,686 MiB) and the row the
CPU-RM reservation and the reserved window are carved from.

Re-measured 2026-12-10 with `fb-stats.c` reading the same control on NVML's handles (status 0 in both arms):
the control shows only rows that are neither reserved nor internal (`mem_mgr_ctrl.c:660`), so stock shows one row,
`0xb500000..0xb2784ffff` = 46,599,488 KiB, which is ours' row 1 after the heap carve. Stock's heap for that table
is 142,016 KiB, so its `fbUsableMemSize` before the carve is 46,741,504 KiB, 41,152 KiB less than the row the
model decodes. That 41,152 KiB is the whole remaining FB difference (the term list matches; see
[fb-info-entries.md](fb-info-entries.md) and [fb-stats.md](fb-stats.md)), and stock's reserved and internal rows
are not readable, so the table has to be attributed from the code.

**Offline code read, 2026-12-10 — should the model build the table?** No. `memmgrInitFbRegions_IMPL`
(`mem_mgr.c:3440`) calls `memmgrInitBaseFbRegions_HAL`, and the HAL dispatch (`g_mem_mgr_nvoc.c:1216`) gives GA102
the FWCLIENT body — the only other body is the VF one — which copies the static-info rows verbatim, so the table
the model parses is the table stock uses. Stock only *adds* rows afterwards, and the measured per-tag sizes name
them: the reserved window (tag 2, `memmgrStateInitReservedMemory_GM107`) and the internal heap (tag 3,
`memmgrRegionSetupCommon`). `memmgrInsertFbRegion` (`mem_mgr_regions.c:197`) refuses to insert into a reserved or
internal row, so both must come out of row 1.

Four of the model's five rows are confirmed as stock's rows by the measured tags and sizes: row 0 (untagged) is
`miscReserved` 185,344 KiB, row 2 (tag 5) is 48,512 KiB, row 3 (tag 4) is 448 KiB, and `total` (`heapGetSize`)
reads 47,173,632 KiB, which is the sum of the model's five rows. Row 4 (tag 1) is the only row that does not
match: stock reports the carveout region as 197,632 KiB where the model's row is 156,672 KiB. Nothing in the
readable tree produces that 40,960 KiB — `memmgrReserveVbiosVgaRegions` is a no-op for GA102,
`memmgrBlockMemLockedMemory` has only a GA100 body, and `_memmgrEnsureTopRsvdCoversActualTop` returns early for a
GSP build and would insert an untagged region, which `miscReserved` rules out. It stays **unattributed**.

The rule the model was missing is the window: `memmgrStateInitReservedMemory_GM107` (`mem_mgr_gm107.c:961`)
subtracts `RM_PAGE_ALIGN_UP(rsvdMemorySize)` from `fbUsableMemSize` before the terms are computed, and the measured
tag-2 region gives that as 192 KiB on this card. With it, stock's usable row is 46,782,656 − 192 − 40,960 =
46,741,504 KiB, which is the row the measured PTE term (97,000 KiB) and the measured heap (142,016 KiB) come from;
the reported heap gap is now 40,896 KiB.

The 40,960 KiB is one quantity, not two: the model books it on the usable row (46,741,504 + 41,152 = 46,782,656 KiB)
where stock books it on the carveout row (197,632 KiB against the model's 156,672 KiB).

## REA attempt 2026-12-10 — where the carveout row is built: closed as unattributable

**Stock in the guest is the open module** (`reports/vfio-guest-0000_0e_00_0-stock.log:472`, "NVRM: loading NVIDIA
UNIX Open Kernel Module for x86_64 620.85.02"), so the open tree *is* stock's CPU-side code and the FWCLIENT body
read above is the one it runs. Decompiled (`memmgrInitBaseFbRegions_FWCLIENT`, file offset `0x2f2740`, Ghidra
`0x3f3880`): it reads the row count at `static_info + 0x140`, copies each 7-word record's base, limit, performance
and tag into `fbRegion[]`, sets `bRsvdRegion` from the record's flag, and sums only the rows with `reserved == 0`
into `fbUsableMemSize`. Nothing in it can change a row size, so the table the model must match is the firmware's
reply verbatim.

The function that builds the rows — `memmgrInitBaseFbRegionsWithGspCarveout_f4f420`, named by the dispatch macro
(`g_mem_mgr_nvoc.h:1367`) — has no body in the open tree, is absent from the built module's symbol table (only the
FWCLIENT and VF bodies exist there), and is absent from the closed 620 RM object
`tmp/open-gpu-kernel-modules-620.85.02/kernel-open/nvidia/nv-kernel.o_binary` (22,092 symbol entries). It exists
only inside the GSP-RM firmware. `kgspGetNonWprHeapSizePortionForGsp` and `memmgrReserveVbiosVgaRegions` have no
body either, and `_kgspEncodeSystemInfo` (`kernel_gsp.c:6052`) sends no region or WPR key, so the CPU side cannot
be the source of a row.

The firmware cannot be read with the available targets. `/usr/lib/firmware/nvidia/620.85.02/gsp_ga10x.bin` is an
ET_REL RISC-V ELF wrapper with no relocations; its `.fwimage` holds one ET_EXEC RISC-V ELF per arch, the ga10x one
at file offset `0x6a040` (entry `0xffffffff93000000`, code LOAD `0xf000` at `0xffffffff92fff000`, data `0x1f000` at
`0xffffffffa3000000`). It is stripped — no symbol table, no section names — and `search_strings` finds no
`region`, `carveout` or `memmgr` text in it, so the builder cannot be located. REA refuses RISC-V on every provider
lane (Ghidra needs `EF_RISCV_FLOAT_ABI_DOUBLE`, the Hopper launcher is missing, IDA and Kuna have no RISC-V lane);
`tmp/rea/gsp_ga10x_elf04.elf` is the extracted copy with `e_flags` set to `0x4` so `open_binary` admits it for
string search. The 40,960 KiB stays **unattributed**.

The rows quoted above are the parsed reply, not a table the model builds: `ga10x_gsp.rs:4888` decodes the
`GMCAPI_CMD_GSP_INIT` answer with `decode_static_info` and prints it at 4938-4957, and `static_info_for_ga10x`
(`gsp_gmc.rs:2153`) only consumes the parsed rows for `pma_total` and `reserved_heap`. Both arms read the same
firmware image and get different values, so the firmware's builder sees different inputs per arm — the system info
the CPU encodes and the WPR layout the CPU programs — and neither input is readable offline for GA102.

What the measurements do pin, since `os` is `total` minus the size of every reserved or internal row
(`mem_mgr_ctrl.c:888-897`) and the exposed row is the only non-reserved one: stock's rows are 185,344 (untagged) /
46,741,504 (usable) / 142,016 (tag 3 heap) / 192 (tag 2 window) / 48,512 (tag 5) / 448 (tag 4) / 197,632 (tag 1)
KiB, which tile the FB and sum to `total` 47,173,632 KiB. The model carries five rows, so it is on the wrong side
of the divergence — a missing rule, not a wrong term.

## Correction 2026-12-11 — the table at `0xac6930` is `chipsetInfo[]`, not an NVKV key table

The table read as a key-descriptor table mapping `fb_region_base` (`0x1011`),
`fb_region_limit` (`0x1012`) and `fb_region_reserved` (`0x1013`) to per-entry
functions and struct slots is the chipset table `CSINFO chipsetInfo[]`
(`nvcst.h:106`). Measured in `tmp/rea/fw09.elf`: each entry is 24 bytes — a u32
packing the device id in the high half with PCI vendor `0x8086` in the low half, a
u32 chipset id, a u64 pointer to that entry's name string, and a u64 code address.
Reading `0xac6930` and its neighbours gives `0x277C/0x100f` → `Glenwood`,
`0x2A40/0x1010` → `Montevina`, `0x2E00/0x1011` → `Eaglelake`, then `0x2E10`,
`0x2E20`, `0x2E30` → `Eaglelake`, `0x0044/0x1012` → `Arrandale/Auburndale`,
`0xD130/0x100c` and `0xD132/0x100c` → `Clarksfield`, `0x3B42/0x100c` →
`P55/PM55/H57`, `0x1C46/0x1014` → `IntelP67-CougarPoint` — the same rows in the
same order as `nvcst.h:106` onwards (`0x277C` at line 129, `0x2E00` at line 131,
`0x0044` at line 135). The numbers that looked like key ids are chipset
enum values from `nvdevid.h` (`CS_UNKNOWN_PCIE = 0x1000`, then `CS_INTEL_3B42 =
0x100c` … `CS_INTEL_277C = 0x100f`, `2A40 = 0x1010`, `2E00 = 0x1011`, `0040 =
0x1012`, `1C10 = 0x1013`, `1C46 = 0x1014`); matching the NVKV key ids is a
coincidence. The "function addresses" are the chipset setup functions: the code
paired with `0x2E00` (`0x101d868`) dereferences an out-of-image window (`auipc` +
`ld` to `0x41843F0`), consistent with the config-space read in `Intel_2E00_setupFunc`
(`chipset_info.c:210`). So the image has no key table, and the builder cannot be
reached from key ids — see [fb-region-constant-scan.md](fb-region-constant-scan.md)
for the measured sweep.


## Re-measured 2026-12-10 after the reorder (both arms, build #8, loader mode)

The permission check now runs against the probed table before the attach lookup:
`GpuTable::probed_instance` (`src/nvidia/src/rmapi/system.rs:274-286`) resolves the device instance from the
table in probe order, which is the table the original's attach built at probe, and `Bound::device`
(`src/nvidia/src/rmapi/gpu.rs:6934-6946`) refuses a non-kernel caller that holds no device node open before it
looks for an attach. Measured in both guests with the dumper, which allocs the device before opening
`/dev/nvidia0` and again after:

```text
stock guest: client 0 (120), device params 27 (0x1B), device size 0 31 (0x1F),
             open /dev/nvidia0 -> fd 4, device with node open 0, subdevice 0,
             control 0x20801320 status 0, region 0 0xb500000..0xb2784ffff (46,599,488 KiB)
ours guest:  client 0 (120), device params 27 (0x1B), device size 0 31 (0x1F),
             open /dev/nvidia0 (the fd number is cut by an interleaved kernel line),
             device with node open 0, subdevice 0,
             control 0x20801320 status 0, region 0 0xb500000..0xb32b2ffff (46,782,656 KiB)
```

The device-alloc status divergence is closed: both arms answer `0x1B` for the control-file-only caller and 0
with the node open. The region-table difference in the last line is the separate carveout-row item, not this one.

Unit test `device_permission_rule_runs_before_the_attach_lookup`
(`src/nvidia/src/rmapi/gpu_tests.rs:181-204`) pins the order: `INSUFFICIENT_PERMISSIONS` for a caller that
holds only the control file, `INVALID_STATE` for a caller the rule does not refuse but whose GPU is not yet
attached, and 0 once `gpu_open(0)` attaches it. Measured 2026-12-10: `1 passed; 0 failed`, and the whole crate
suite is 1965 passed / 0 failed with `fmt` and `clippy` clean.

What the reorder does not claim: stock's own order is instance-valid → device-enabled → `_deviceInit` → the
permission check (`device.c:120-150`), so in stock the permission check is always reached after the GPU is
already resolved from the probe-time table. The model cannot follow that order literally because it has no
attach until the node is opened, so the rule runs against the probed table instead. The departure at attach
time is unchanged, and the guest confirms both arms still answer 0 for the same call once the node is open.

## Guest userspace test assertions moved with the reorder (2026-12-10)

`tests/vm/rmapi_user_test.c` asserts the device alloc of a caller that holds no device node open, so two
assertions carried the model's old `0x40` and now carry `0x1b`:

- `tests/vm/rmapi_user_test.c:236-240` — the first device alloc, before any device node is opened;
- `tests/vm/rmapi_user_test.c:641-643` — the same alloc after the last device-node close, where the GPU is
  detached and the process holds no node.

The values follow the rule chosen for the model (the permission check before the attach lookup), not a reading
of what the model happened to answer.

**How to run:** `sh tools/validate_all.sh --offline` — the `guest`, `guest_iommu`, `guest_efi` and
`guest_iommu_efi` steps run the EDU guest and the `result_gate` step checks the recorded results.

**Measured 2026-12-10:** the first run after the code change failed in both guest modes at
`NV_RS_VM_RMAPI_FAIL line 239 errno 22` (`reports/vm-adapter-serial.log`), which is the assertion above. After
the assertions were moved, the gate is green: 39 pass, 5 skip (`native_compute`, `parity_ledger_strict`,
`gsp_620_headers`, `gp106_oracles`, `live`), 1966 tests passed, 0 failed, no `memcpy`/`memset`/`memmove`,
largest stack 984, no GOT relocations, IBT enforced.