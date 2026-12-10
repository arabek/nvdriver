# FB stats control (`0x2080132f`, `rmapi/fb_stats.rs`)

`NV2080_CTRL_CMD_FB_STATS_GET` is the only userspace view of the CPU-RM's reserved-block log, so it is where the
per-owner term values of the reserved heap become observable (`docs/tests/fb-stats.md`). It is a CPU-RM control
(table flags `0x8`, no `ROUTE_TO_PHYSICAL`), so the model answers it on the host in `gsp_route::pre` and gets only
the GSP entry from GSP-RM, by the nested `0x2080132a` RPC on the internal client and subdevice.

## Params layout (9728 bytes)

`total` +0, `os` +8, `gspCarveout` +16, `miscReserved` +24, `cpuFbInfo` +32, `gspFbInfo` +4880. One entry is
4848 bytes: `reservedHeap` +0, `reservedHeapFree` +8, `reserved` +16, `fbBlockInfo[201]` +24, 24 bytes per owner
(`allocSize` +0, `numBlocks` +8, `rsvdSize` +16). 9728 is larger than one 620 RPC record, which is why the control
cannot be forwarded whole.

## Invariants

- The writes happen in the original's order, because a failure stops it mid-block: `total`, the two CPU rows,
  `heapGetFree`, the owner table, then the GSP carveout and the nested RPC, then `os` and `miscReserved`. A tagged
  row that is missing returns `NV_ERR_GENERIC` (`0xffff`) before anything after it is written; a failing nested RPC
  returns its status before `os` and `miscReserved`. `status::UNKNOWN_ESCAPE` is the same code, which is what the
  model answered before this control existed — so `0xffff` here is `NV_ERR_GENERIC`, not `NOT_SUPPORTED` (`0x56`).
- `total` is `heapGetSize`, which for a GSP client is the whole framebuffer: the rows tile it (measured
  47,173,632 KiB). `os` is `total` less every row that is a reserved region or the internal heap; `miscReserved` is
  the part of that which carries no tag.
- The model parses the region table, it does not build it. The two rows the CPU-RM adds to that table itself — the
  reserved window (tag 2) and the reserved heap (tag 3) — are `fb_heap_gmc::RESERVED_WINDOW` and
  `fb_heap_gmc::reserved_heap`, so `fb_stats` takes them as inputs. `parse_static_info` (the 580 layout) reads only
  base/limit/reserved/protected, so its rows carry no tag; the tag comes from the NVKV decode.
- `rsvdSize` per owner is the term list (`fb_heap_gmc::Terms`), which is the values `NV_FB_RSVD_BLOCK_LOG_ENTRY_ADD`
  logs. The fast/slow cap changes only the two totals, never a logged entry, so the term values are the uncapped
  ones. The UVM term has no log entry and is never reported.
- `allocSize`/`numBlocks` come from walking the model's internal-heap block list, as `_dumpFbBlockInfo` walks
  `pHeap->pBlockList`. `reservedHeapFree` is the heap row less the blocks on it, which is `heapGetFree`.

## Block tags

Stock tags a block at the allocating path (`memdescTagAlloc`); a block whose tag is outside the owner range is
reported at the last entry (`fbBlockInfo[200]`). The model tags only what the open tree establishes:

| block | tag | evidence |
|---|---|---|
| GR global bundle CB | CIRCULAR_BUFFER (15) | `kgraphics_gm200.c:175` |
| GR global pagepool | PAGE_POOL (16) | `kgraphics_gm200.c:203` |
| GR global attribute CB | ATTR_BUFFER (13) | `kgraphics_gm200.c:231` |
| GR global priv access maps | ACCESS_MAP (17) | `kgraphics_gm200.c:269` |
| per-channel context buffers | CONTEXT_BUFFER (12) | `kernel_graphics_context.c:1186` |

RTV_CB and everything else (instance blocks, page tables, USERD) is untagged in the open tree, so the model reports
those blocks at entry 200. Stock reports them under its `UNNAMED_TAG_*` values, which cannot be attributed from the
open tree — that is a divergence of its own, not a stub.

## Limits

`fb_heap_gmc::MAX_BLOCKS` is 128: stock's `pBlockList` has no size limit, so a block the model cannot record is not
reported, and a block dropped after the list filled is not removed from the sums. The model's block list is its own
allocations, so its `allocSize`/`numBlocks` are its own numbers, not stock's.

## Measured for the model arm (2026-12-10, guest, `docs/tests/fb-stats.md`)

total 47,173,632 KiB, `miscReserved` 185,344 KiB, CPU `reserved` 192 KiB, CPU `reservedHeap` 142,080 KiB, PTE term
97,084 KiB, `gspCarveout` 156,672 KiB, `os` 46,640,384 KiB. `os` is the model's usable row after its own window and
heap carve (46,782,656 − 192 − 142,080), which is where the unit test pins it, and the run reproduces it. Stock's
`os` is 46,599,488 KiB, so the difference is 40,896 KiB: the unattributed 40,960 KiB carveout row less the 64 KiB
rounding. `total`, `miscReserved`, the window and every other tagged term match stock exactly. The PTE term is
84 KiB above stock's because the model computes it on its own usable row (`usable_total`: the row less the
192 KiB window); the unit tests now pin that shape, not the row size. The GSP entry is GSP-RM's own answer to
`0x2080132a` for the model's allocations, so its `allocSize`/`numBlocks`/`reservedHeapFree` are the model's own,
not stock's.

## How to run

```sh
gcc -O1 -o tmp/fb-stats docs/tests/fb-stats.c -ldl
sudo -n python3 tools/vm/run_vfio_guest.py --driver rust --cmd '/repo/tmp/fb-stats'
```

Unit tests: `cargo test -q --lib -- 'rmapi::fb_stats'` and `cargo test -q --lib -- 'gpu::fb_heap_gmc::tests'`.