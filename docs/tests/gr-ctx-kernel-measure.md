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
refusal is therefore a divergence, not a stock behavior, and the predicted total `0xF74000` is still not
measured on the model side.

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

- FECS reports alignment `0x10000` while the traced rule gives `0x1000`. Under the formula above this means
  stock's FECS memdesc carries `Alignment = 0x10000`, but `kgraphicsAllocGlobalCtxBuffers_GP100` passes
  `fecsBufferAlign` from the static table straight into `memdescCreate` (`mem_desc.c:410` sets
  `pMemDesc->Alignment = Alignment`), and the table entry the test reads for the FECS engine is
  `0x10000/0x1000` (size/align). So either the FECS engine id is not the entry the test read as `0x17`, or
  the alloc path raises the alignment after `memdescCreate`. Needs the engine-id enum value from the closed
  driver to settle. It does not change the total, since `0x10000` is already a distinct alignment from the
  other entries.
- The model side has not been re-measured with the traced page-size rule (the BUNDLE CB keeps `0x3000`
  with the 4 KB page, so the predicted total is `0xF74000`). Blocked on the machine: no GPU work until the
  user confirms the crash cause and approves it.
