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

The dumper's call shape is not NVML's: it passes `hRoot = hParent = hNew = 1` for the client, and stock
accepts that while ours requires `hParent == 0` for a client allocation. NVML's own allocs succeed in both
guests, so the failure is the dumper's shape, not a control answer. Closing it needs stock's rule for a
client alloc read from the closed driver.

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
reserved rows are GSP-RM's own regions. Stock's heap size for this table is 44,416 KiB smaller than the
model's; the entries and the term list are in
[fb-info-entries.md](fb-info-entries.md).
