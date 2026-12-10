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
(`NV_ERR_INVALID_STATE`) from the GSP mirror route (`gsp_route.rs:4407`, `ensure_client`) where stock answers
`0x1B` for the same call. The control still answers `0x57` on both sides because the device object was never
made, so the region table is still only readable from the model's decode below. The dumper's shape is not
NVML's, and NVML's device allocs succeed in the same guest, so this remains the dumper's call, not a control
answer: unattributed.

The device alloc failure itself is still unattributed: NVML's own device allocs succeed in the same guest,
so the permission answer belongs to the dumper's call, not to the driver.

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
