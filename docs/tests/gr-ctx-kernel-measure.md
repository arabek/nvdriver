# Kernel-privilege read of the GR context-buffer table (`gr-ctx-kernel-measure.c`)

Reads `NV2080_CTRL_CMD_GR_GET_CTX_BUFFER_INFO` (`0x20801219`) as a kernel RM client, which is the only
way the per-entry table is observable at all: a root user process is `RS_PRIV_LEVEL_USER_ROOT` and both
drivers answer `0x1b` (see `docs/tests/gr-ctx-buffers.md`). The module also reads `0x20801218` for the
same channel, so the total walk can be checked against the entries it reports.

The kernel RM entry point is what grants the privilege: `XlateUserModeArgsToSecInfo`
(`entry_points.c:190`) sets `RS_PRIV_LEVEL_KERNEL` when `bUserModeArgs == NV_FALSE`, which is the path
`rm_kernel_rmapi_op` (`osapi.c:4692`) uses. So a module calling `nvidia_get_rm_ops()` + `op(sp, ops_cmd)`
with `op = NV04_CONTROL` (0x36) reads the table that the driver builds for a channel.

## Run

```sh
NV_RS_CAPTURE_BDF=0000:0e:00.0 sh tools/gr_ctx_measure.sh                          # stock 620.85.02
NV_RS_CAPTURE_BDF=0000:0e:00.0 GR_CTX_SIDE=model sh tools/gr_ctx_measure.sh        # nvidia_rs
```

`tools/gr_ctx_measure.sh` does the whole leg: health check, module build, the A/B swap (stock side only),
the user-side process that owns the handles, `insmod`, the table from dmesg, `rmmod`, restore. Build alone:

```sh
make -C /lib/modules/$(uname -r)/build M="$PWD/tmp/gr-ctx-kernel-measure" modules
```

## Gotchas found running it

- `nvidia_get_rm_ops` compares `rm_ops->version_string` against `NV_VERSION_STRING`, so the module must set
  it to `620.85.02` for stock. For `nvidia_rs` it must be `580.178.04`, because
  `nv_rs_modeset_get_rm_ops` (`src/nvidia/kernel/modeset_ffi.rs`) only accepts the 580.x ABI branch. A
  mismatch returns `0xffff` (`NV_ERR_GENERIC`), which looks like a failure of the op, not of the version.
- `nvidia_get_rm_ops` is not linkable from a module outside the driver's own tree, so its address is passed
  as a module parameter (`ops_addr`), read from `/proc/kallsyms`.
- The client, subdevice and channel must exist while the module runs, so `docs/tests/gr-ctx-buffers.py`
  makes them and sleeps for `GR_MEASURE_HOLD` seconds; its handles are passed as module parameters. A raw
  RM channel alloc needs a mapped GP FIFO VA, so libcuda makes the channel.
- Struct sizes the module asserts at build time: `NVOS54_PARAMETERS` 32, `NV2080_CTRL_GR_CTX_BUFFER_INFO`
  80, params 5136 (`bufferCount` capped at 64 entries), the `rmapi_op` union at offset 8.

## Measured — stock 620.85.02, GA102 (RTX A6000), run 2026-12-09 13:21

`0x20801219` status `0x0`, count 10; `0x20801218` status `0x0`, total `0xF74000`. Order as reported
(sorted by alignment descending, then stable):

| # | type | align | size | page | pagecount | aperture | kind | pa |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 0 | 5 (attribute) | `0x200000` | `0xa00000` | `0x200000` | 2130 | VIDMEM | 6 | `0xb2f400000` |
| 1 | 4 (pagepool) | `0x10000` | `0x20000` | `0x10000` | 32 | VIDMEM | 6 | `0xb2ff90000` |
| 2 | 6 | `0x10000` | `0x80000` | `0x10000` | 128 | VIDMEM | 6 | `0xb2ffb0000` |
| 3 | 9 (FECS) | `0x10000` | `0x10000` | `0x1000` | 16 | SYSMEM | 0 | `0x286080000` |
| 4 | 10 | `0x10000` | `0x80000` | `0x10000` | 128 | VIDMEM | 6 | `0xb2ff10000` |
| 5 | 11 | `0x10000` | `0x80000` | `0x10000` | 128 | VIDMEM | 6 | `0xb2fe90000` |
| 6 | 0 (MAIN) | `0x1000` | `0x199000` | `0x1000` | 409 | VIDMEM | 0 | `0xc000000` |
| 7 | 2 (PATCH) | `0x1000` | `0x5000` | `0x1000` | 5 | VIDMEM | 0 | `0xb5e0000` |
| 8 | 1 (PM) | `0x1000` | `0x12000` | `0x1000` | 18 | VIDMEM | 0 | `0xc200000` |
| 9 | 3 (BUNDLE) | `0x1000` | `0x3000` | `0x1000` | 3 | VIDMEM | 6 | `0xb301e2000` |

Every entry is `contig=1 global=1 devdesc=1` except MAIN/PATCH/PM, which are `global=0 local=1`. The
total is `sum(sizes) + sum(distinct alignments)` = `0xD63000 + 0x211000 = 0xF74000`, matching the walk in
`src/nvidia/kernel/ga10x_objects.rs` (`ctx_buffer_total`).

The run's output is from the boot that ended at 13:28 (the machine reset before the leg finished); it is
preserved in `journalctl -b -1` and the handles in `captures/gr-ctx-kernel-measure.stdout`.

## Guest route (no host module swap), measured 2026-12-09 18:20

`sh tools/vm/gr_ctx_measure_guest.sh stock|model` builds the module against the running kernel, boots a
QEMU/KVM guest with the A6000 passed through, and hands `tools/vm/gr_ctx_guest_leg.sh` to the guest as its
command. The leg runs `docs/tests/gr-ctx-buffers.py` with `GR_MEASURE_HOLD`, takes its handles from the
process output, reads the RM entry symbol from `/proc/kallsyms`, insmods the module with it, and prints the
table from dmesg. The symbol differs by side: stock exports `nvidia_get_rm_ops`, the model does not use that
name (`src/nvidia/kernel/modeset_ffi.rs:6`) and exports `nv_rs_modeset_get_rm_ops`; both take the ops struct
as the single argument and read `version_string` from it, so the module's call shape is the same for both.

Stock side in the guest — the table is identical to the host run entry for entry and the total is the same:
status `0x0`, count 10, total `0xF74000`, FECS entry (type 9) `align=0x10000 page=0x1000`. So the guest is a
faithful environment for this control, and the guest route is the route to use from now on: it needs no
module swap.

Model side in the same guest — `0x20801219 status=0x23` (`NV_ERR_INVALID_CLIENT`), all 64 entries zero, and
`0x20801218` was not reached. The model requires the caller to own the client it names
(`Server::client_owned_by`, `src/nvidia/src/rmapi/server.rs:660`), and the kernel RM entry calls with
`owner = KERNEL_MODESET_OWNER` (`src/nvidia/kernel/rmapi_node.rs:3738`), so a kernel caller acting on a user
process's client is refused. Stock's control path has no ownership check at all:
`serverGetClientUnderLock(&g_resServ, pRmCtrlParams->hClient, &pClient)` (`control.c:143`) resolves any
client, and `rmControlValidateClientPrivilegeAccess` (`control.c:678`) checks privilege only. The model's
refusal is therefore a divergence, not a stock behavior; the client rule was fixed (see the model side below)
and the predicted total `0xF74000` is now measured on the model side.

Two harness fixes came from running the leg. The leg must `wait` for the measurement process to exit before
returning: its client close is what drops the module's refcount, and the guest's clean-unload check runs right
after the leg returns, so a still-running process makes `rmmod` fail with EBUSY (measured: refcount 29 at the
leg's exit, 0 two seconds later; the leg now reports `rmmod_ok` and `clean_unload` true). The runner's log path
must translate both `:` and `.` in the BDF — `tr ':_' '__'` left the `.` and produced a path that does not exist.

## The reported fields, from the binary

`kgrctxFillCtxBufferInfo_IMPL` (`0x37a900`) is what fills one entry, and it is exact:

- bufferType = the caller's id; handle = the memdesc pointer; pageCount = memdesc field 3; aperture =
  `memdescGetAddressSpace`; kind = `memdescGetPteKindForGpu`; physAddr = `kgmmuEncodePhysAddr` of the root
  memdesc's first page; contig = `memdescGetContiguity`; pageSize = `memdescGetPageSize` (resolved if 0);
  size = memdesc field 7; **alignment = `align_up(memdesc field 5, pageSize)`**, or `pageSize` when field 5
  is 0.

So every reported alignment is `max(static align, page size)` as the model computes it — which is what the
measured table shows for all nine entries.

## Second run (2026-12-09 15:57, stock side) — same table

The leg ran again through `tools/gr_ctx_measure.sh` and produced the identical table (status 0, count 10,
total `0xF74000`), only the FECS physAddr moved (`0xe5d380000`). The machine crashed about two minutes later,
during the restore step after the stock modules were unloaded; no dump was captured. See `.agents/HANDOFF.md`.

## Still open

- FECS reports alignment `0x10000` while the traced rule gives `0x1000`. Stock's readable form of the
  static table (`0x801707`, engine `0x17` = `..._ENGINE_ID_GRAPHICS_FECS_EVENT`) says `size 0x10000 /
  align 0x1000`, and `kgraphicsAllocGlobalCtxBuffers_GP100` passes that alignment straight into
  `memdescCreate`, so the entry's own alignment is not what raises it. The mechanism is the ctxbuf pool
  (derived from the open tree, not measured): `memdescCreate` stores the requested alignment, but
  `memdescAllocList` overwrites `pMemDesc->Alignment` with the alignment the allocator actually used
  (`mem_desc.c:997`), and for a contiguous buffer the pool takes the smallest chunk ≥ size — for `0x10000`
  that is the 64 KiB chunk — so the reported alignment becomes `0x10000`. The caller then overrides the page
  size to 4 KB (`memmgrSetMemDescPageSize_HAL(..., RM_ATTR_PAGE_SIZE_4KB)`), which is why the entry reports
  `page 0x1000` with `align 0x10000`. The model has no ctxbuf pool, so it reports the table alignment
  `0x1000`; the pool chunk size for GA102 is not measured. It does not change the total, since `0x10000` is a
  distinct alignment group either way. Two open-tree facts fix the shape of the rule:
  `kgrctxFillCtxBufferInfo` reports `align_up(pMemDesc->Alignment, pageSize)`
  (`kernel_graphics_context.c:442`), and `pMemDesc->Alignment` is the alignment the allocator used
  (`mem_desc.c:997`). The page-size rules cannot raise FECS to `0x10000`: `pCtxAttr` (`GR_BUFFER_ATTR`) carries
  only `pAllocList` and `cpuAttr`, so the memdesc is created with no page-size or compression attr, and
  `memmgrAllocDetermineAlignment_GM107` then gives `max(hwAlignment, pageSize - 1)` = `0x1000` for a 4 KB attr
  (`mem_mgr_ga100.c:92` only raises it to `comprPageSize` when compression is requested, which it is not here);
  and for an RM-internal sysmem buffer `memmgrDeterminePageSize` keeps the OS page size
  (`_memmgrPickDefaultSysmemPageSize`, `hClient == 0`). So the term that raises it is the pool chunk:
  `pool_alloc.c:117` gives `POOL_CONFIG_CTXBUF_4K` a chunk of `PMA_CHUNK_SIZE_64K`, and `ctx_buf_pool.c:621-625`
  takes a whole chunk for a contiguous buffer, so the alignment becomes the chunk size. The measured entry
  confirms it: `size 0x10000` is `ActualSize` (the requested size), while `pageCount 16` on `page 0x1000` is a
  64 KiB alloc — exactly one chunk. The caller's `RM_ATTR_PAGE_SIZE_4KB` override (`kgraphics_gp100.c:295`)
  applies to the page only, which is why the entry keeps `align 0x10000` with `page 0x1000`. The model has no
  pool, so it reports the table's `0x1000`; matching stock means modelling the pool chunk.
- The model side was measured with the traced page-size rule on 2026-12-09 through the guest route: the
  total is `0xF74000` as predicted (see the model-side section below).

## Model side measured (2026-12-09, guest route, loader path)

With the client rule in place the call reaches the control table instead of being refused, so the first
re-run answered `0x56` (`NV_ERR_NOT_SUPPORTED`) with 64 zero entries: the model had no handler for
`0x20801219` at all (`ctrl_ext7.rs:1598` is the GV100-verified answer for the non-GSP path, and the
pointer-control list says nvdriver's own server answers this command, so the handler belongs in the model).

After the handler was added to the kernel route (`gsp_route.rs`, from `objs::channel_info` plus the
per-entry fields in `ga10x_objects.rs`) and the route's client gate was given the same kernel-caller
exemption as `control_plan`, the same leg reports the table and the total:

```text
kernel client: 0x20801219 status=0x0 count=10
ENTRY  0 type= 5 align=0x200000 size=0xa00000 page=0x200000 pagecount=2129 ap=VIDMEM kind=0x6 global=1 devdesc=1
ENTRY  1 type= 4 align=0x10000  size=0x20000   page=0x10000  pagecount=32   ap=VIDMEM kind=0x6 global=1 devdesc=1
ENTRY  2 type= 6 align=0x10000  size=0x80000   page=0x10000  pagecount=128  ap=VIDMEM kind=0x6 global=1 devdesc=1
ENTRY  3 type=10 align=0x10000  size=0x80000   page=0x10000  pagecount=128  ap=VIDMEM kind=0x6 global=1 devdesc=1
ENTRY  4 type=11 align=0x10000  size=0x80000   page=0x10000  pagecount=128  ap=VIDMEM kind=0x6 global=1 devdesc=1
ENTRY  5 type= 0 align=0x1000   size=0x199000  page=0x1000   pagecount=409  ap=VIDMEM kind=0x6 global=0 local=1 devdesc=0
ENTRY  6 type= 2 align=0x1000   size=0x5000    page=0x1000   pagecount=5    ap=VIDMEM kind=0x6 global=0 local=1 devdesc=0
ENTRY  7 type= 1 align=0x1000   size=0x12000   page=0x1000   pagecount=18   ap=VIDMEM kind=0x6 global=0 local=1 devdesc=0
ENTRY  8 type= 3 align=0x1000   size=0x3000    page=0x1000   pagecount=3    ap=VIDMEM kind=0x6 global=1 devdesc=1
ENTRY  9 type= 9 align=0x1000   size=0x10000   page=0x1000   pagecount=16   ap=SYSMEM kind=0x0 global=1 devdesc=1
kernel client: 0x20801218 status=0x0 total=0xf74000
```

Against the stock table, sizes, page sizes, aperture, contig, the global/local/devdesc flags, and the
sorted order all match. Two rules the measurement corrected, both re-measured after the fix:

1. `pageCount` is the *requested* size rounded up to a page, not floor-divided. Entry 0 was requested as
   `0x851200`, which is 2130 pages rounded up (`0x852000`); the first run's floor division gave 2129.
   Fixed in `ctx_buffer_pagecount`.
2. `kind` follows the buffer, not the aperture: the global buffers report `6`, the per-channel local
   buffers (MAIN, PATCH, PM) report `0`, and the system-memory FECS buffer reports `0`. The first run
   reported `6` for the locals. Fixed in `ctx_buffer_aperture_kind`; the enum values are not in the open
   tree and the rule was not traced, so these are measured constants.

The only remaining field difference is the FECS alignment (`0x10000` stock, `0x1000` here), already
recorded above, and `bufferHandle`, which stock fills with the memdesc pointer and the model has none of.

### Re-measured in both boot modes (2026-12-09 23:35)

The card is back. The post-reboot check is clean (`tainted` 4160, no driver task in state `D`), config space
reads `10de:2230`, IOMMU group 34 is still isolated, and BAR0 reads normally again, so the leg runs on both
arms. The model side through the guest route gives the same table entry for entry under the direct loader and
under OVMF; only `pa` differs (`0x8000000008400000` under the loader, `0x8000000006c00000` under OVMF):

```text
kernel client: 0x20801219 status=0x0 count=10
ENTRY  0 type= 5 align=0x200000 size=0xa00000 page=0x200000 pagecount=2130 ap=VIDMEM kind=0x6 global=1 devdesc=1 pa=0xb12c00000
ENTRY  1 type= 4 align=0x10000  size=0x20000   page=0x10000  pagecount=32   ap=VIDMEM kind=0x6 global=1 devdesc=1 pa=0xb12a60000
ENTRY  2 type= 6 align=0x10000  size=0x80000   page=0x10000  pagecount=128  ap=VIDMEM kind=0x6 global=1 devdesc=1 pa=0xb12a80000
ENTRY  3 type=10 align=0x10000  size=0x80000   page=0x10000  pagecount=128  ap=VIDMEM kind=0x6 global=1 devdesc=1 pa=0xb12b00000
ENTRY  4 type=11 align=0x10000  size=0x80000   page=0x10000  pagecount=128  ap=VIDMEM kind=0x6 global=1 devdesc=1 pa=0xb12b80000
ENTRY  5 type= 0 align=0x1000   size=0x199000  page=0x1000   pagecount=409  ap=VIDMEM kind=0x0 global=0 local=1 devdesc=0 pa=0xb13614000
ENTRY  6 type= 2 align=0x1000   size=0x5000    page=0x1000   pagecount=5    ap=VIDMEM kind=0x0 global=0 local=1 devdesc=0 pa=0xb137bf000
ENTRY  7 type= 1 align=0x1000   size=0x12000   page=0x1000   pagecount=18   ap=VIDMEM kind=0x0 global=0 local=1 devdesc=0 pa=0xb137ad000
ENTRY  8 type= 3 align=0x1000   size=0x3000    page=0x1000   pagecount=3    ap=VIDMEM kind=0x6 global=1 devdesc=1 pa=0xb12a5c000
ENTRY  9 type= 9 align=0x1000   size=0x10000   page=0x1000   pagecount=16   ap=SYSMEM kind=0x0 global=1 devdesc=1 pa=0x8000000008400000
kernel client: 0x20801218 status=0x0 total=0xf74000
```

`pagecount=2130` for entry 0 and `kind=0` for the three local buffers: both corrected rules are measured, not
just implemented. Entry order differs from stock only because the FECS entry sits in a different alignment
group; every other field matches.
