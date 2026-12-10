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
| 3 | 0xb35a90000 | 0xb35afffff | 0x70000 | 4 | 0 | 0 | 0 |
| 4 | 0xb35b00000 | 0xb3f3fffff | 0x9900000 | 1 | 0 | 0 | 0 |

Row 1 is the only row with `reserved == 0`, so it is the whole of `fbUsableMemSize` (0xb27630000 = 45,686 MiB)
and the row the CPU-RM reservation is carved from. Row 2's tag 5 is the GSP-RM reserved heap; the other
reserved rows are GSP-RM's own regions.

Re-measured 2026-12-10 with `fb-stats.c` reading the same control on NVML's handles (status 0 in both arms):
the control shows only rows that are neither reserved nor internal (`mem_mgr_ctrl.c:660`), so stock shows one row,
`0xb500000..0xb2784ffff` = 46,599,488 KiB, which is ours' row 1 after the heap carve. Stock's heap for that table
is 142,016 KiB, so its `fbUsableMemSize` before the carve is 46,741,504 KiB, 41,152 KiB less than the row the
model decodes. That 41,152 KiB is the whole remaining FB difference (the term list matches; see
[fb-info-entries.md](fb-info-entries.md) and [fb-stats.md](fb-stats.md)), and it stays unattributed because
stock's reserved and internal rows are not readable.
