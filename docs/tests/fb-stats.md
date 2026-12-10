# FB reserved-block log dumper (`0x2080132f`, `fb-stats.c`)

**Source:** [`fb-stats.c`](fb-stats.c) — interposes `ioctl` to capture the handles NVML allocates, then reads
`NV2080_CTRL_CMD_FB_STATS_GET` (params 9728) and `NV2080_CTRL_CMD_FB_GET_FB_REGION_INFO` (params 904) on
NVML's own client and subdevice. It has to use NVML's handles and its fd: the dumper's own alloc shape fails
in the stock guest (the device alloc answers `0x1B`, see [fb-region-info.md](fb-region-info.md)), and the control
answers `0x23` (`NV_ERR_INVALID_OBJECT_OLD`) when it is issued on a different fd than the one that made the
client, so the fd is recorded with each alloc record.

**How to run:**
```sh
gcc -O1 -o tmp/fb-stats docs/tests/fb-stats.c -ldl
sudo -n python3 tools/vm/run_vfio_guest.py --driver stock --cmd '/repo/tmp/fb-stats'
sudo -n python3 tools/vm/run_vfio_guest.py --driver rust --modparams 'ga10x_gsp_rm=620' --cmd '/repo/tmp/fb-stats'
```

**Verifies:** the per-term values of the CPU-RM reserved heap (`NV_FB_RSVD_BLOCK_LOG_ENTRY_ADD`,
`memmgrCalcReservedFbSpaceHal_GM107`), which is the only way to read them from userspace, and the region row the
heap is carved from.

## Measured (2026-12-10, oldbox, RTX A6000 GA102, stock guest)

Both controls answer status 0.

```text
FB_STATS_GET: total 47173632 KiB, os 46599488 KiB, gspCarveout 197632 KiB, miscReserved 185344 KiB
  cpu entry: reservedHeap 142016 KiB, reservedHeapFree 127140 KiB, reserved 192 KiB
    idx 1 owner CONTEXT_BUFFER     rsvd 39936 KiB
    idx 2 owner ATTR_BUFFER        rsvd     0 KiB
    idx 4 owner CIRCULAR_BUFFER    rsvd  1024 KiB
    idx 6 owner ACCESS_MAP         rsvd   512 KiB
    idx 16 owner USERD_BUFFER      rsvd  2048 KiB
    idx 17 owner RUNLIST_ENTRIES   rsvd   448 KiB
    idx 18 owner PAGE_PTE           rsvd 97000 KiB
    idx 19 owner MMU_FAULT_BUFFER   rsvd     0 KiB
  gsp entry: reservedHeap 48512 KiB, reservedHeapFree 17288 KiB, reserved 448 KiB
```

The logged entries sum to 140,968 KiB; the UVM term (1,024 KiB, `memmgrCalcReservedFbSpaceForUVM_GM107`) has no
log entry, so the sum is 141,992 KiB, which rounds to 64 KiB and gives the measured heap region 142,016 KiB.
Every term matches the model's term list once the big page is 64 KiB (`kgmmuGetMaxBigPageSize_GM107` =
`defaultBigPageSize`, which the 620 HAL table sets to 64 KiB for GA102; the 128 KiB branch needs the
per-address-space registry key), except that the PTE term is computed on stock's usable row.

Stock's usable row is `os` + heap = 46,741,504 KiB. With a 64 KiB big page the PTE term for that row is
91,292 + 5,708 = 97,000 KiB, exactly the measured value. The model's region table gives 46,782,656 KiB,
41,152 KiB more, which is the whole remaining difference (88 KiB of PTE term, 64 KiB after the rounding). The
access map term is real on this card: `kgraphicsDoesUcodeSupportPrivAccessMap` is true and
`pGpu->userRegisterAccessMapSize` is 512 KiB, so the model now carries it as an input (`PRIV_ACCESS_MAP`).

## Region rows

The region control exposes only rows that are neither reserved nor internal (`mem_mgr_ctrl.c:660`), so each arm
shows one row:

| arm | base | limit | KiB |
|---|---|---|---|
| stock | `0xb500000` | `0xb2784ffff` | 46,599,488 |
| ours | `0xb500000` | `0xb32b2ffff` | 46,782,656 |

Stock's row is the row after the heap carve, ours is the row before it. Stock's heap (142,016 KiB) plus its row
gives 46,741,504 KiB, 41,152 KiB less than the row the model decodes; stock's full table is not readable, so the
gap has to be attributed from the code (see [fb-region-info.md](fb-region-info.md)): 192 KiB is the reserved window
stock subtracts from `fbUsableMemSize` (`memmgrStateInitReservedMemory_GM107`, `mem_mgr_gm107.c:961`) and books as
the tag-2 region, and the other 40,960 KiB is the carveout row, which stays unattributed. The 41,152 KiB is not the
term list: the terms match as shown above.

In ours' guest the same dumper answers `0x20801320` status 0 with the model's own row
(`0xb500000..0xb32b2ffff`, 46,782,656 KiB) and `0x2080132f` status `0xffff`. That `0xffff` is
`NV_ERR_GENERIC` (`status::UNKNOWN_ESCAPE`), not `NV_ERR_NOT_SUPPORTED` (`0x56`): before the control existed the
model answered every unimplemented subdevice control with `0xffff`, which happens to be the same code the original
returns when a tagged region row is missing (`mem_mgr_ctrl.c:838`).

The control is implemented now (`rmapi/fb_stats.rs`, `docs/FB_STATS.md`): the CPU part from the model's rows, its
term list and its internal-heap block list, plus the nested `0x2080132a` RPC for the GSP entry.

## Measured (2026-12-10, oldbox, model arm in the same guest)

Status 0, the model's own rows. The arm needs `--modparams 'ga10x_gsp_rm=620'`: without a profile the module
requests the 580 firmware, which is not installed here, so the boot fails with
`gsp firmware: request_firmware fffffffffffffffe` and the dumper reports `no client/subdevice handle from NVML`
(measured: run rc 1).

```text
FB_STATS_GET: total 47173632 KiB, os 46640384 KiB, gspCarveout 156672 KiB, miscReserved 185344 KiB
  cpu entry: reservedHeap 142080 KiB, reservedHeapFree 129732 KiB, reserved 192 KiB
    idx 1 CONTEXT_BUFFER     rsvd 39936  alloc     0 KiB blocks 0
    idx 2 ATTR_BUFFER        rsvd     0  alloc 10240 KiB blocks 1
    idx 4 CIRCULAR_BUFFER    rsvd  1024  alloc    12 KiB blocks 1
    idx 5 PAGE_POOL          rsvd     0  alloc   128 KiB blocks 1
    idx 6 ACCESS_MAP         rsvd   512  alloc  1024 KiB blocks 2
    idx 16 USERD_BUFFER      rsvd  2048  alloc     0 KiB blocks 0
    idx 17 RUNLIST_ENTRIES   rsvd   448  alloc     0 KiB blocks 0
    idx 18 PAGE_PTE          rsvd 97084  alloc     0 KiB blocks 0
    idx 200 untagged         rsvd     0  alloc   944 KiB blocks 4
  gsp entry: reservedHeap 48512 KiB, reservedHeapFree 18696 KiB, reserved 448 KiB
```

Every field the model can establish matches its own rule, and the difference from stock is only the two known
ones: the carveout row (40,960 KiB, unattributed) and the 64 KiB rounding of the heap region, which together give
the 40,896 KiB `os` difference. `total`, `miscReserved`, the window, and every other tagged term match stock
exactly. `PAGE_PTE` is 97,084 KiB against stock's 97,000 because the model computes it on its own usable row
(`usable_total`: the row less the 192 KiB window), where stock's row is already 40,960 KiB smaller.
`allocSize`/`numBlocks` are the model's own internal-heap allocations (its bringup allocated blocks; stock's run
had none), and the GSP entry is GSP-RM's answer for the model's allocations, so its `reservedHeapFree` differs
from stock's by that alone.

`nvidia-smi -q` on the same arms: stock Total 46068 / Free 45507 / Used 560 MiB, ours Total 46068 / Free 45550 /
Used 517 MiB. `Used` is 0 for a client with nothing allocated on both sides, so the difference is the reservation
alone.The seven sizes are the firmware's rows (185,344 / 46,741,504 / 48,512 / 448 / 197,632 KiB) plus the two the
CPU-RM books itself (window 192, heap 142,016), and the last two are carved out of the usable row, so the table
tiles the FB with the post-carve row 46,599,488 KiB: `os` + every reserved or internal row = `total`. The row
builder lives only in the GSP-RM firmware and no RISC-V REA lane is available, so it cannot be attributed here
(REA attempt, 2026-12-10, in [fb-region-info.md](fb-region-info.md)). 
