# The `ALLOC_MEMORY` record layout is chosen by the RPC version

Read this before changing `AllocMemoryHeader::encode`, before adding a record whose layout depends on the
interface version, or before answering a diverging status for an `ALLOC_MEMORY` registration.

`g_rpc_private.h:3085-3090` installs one `rpcAllocMemory_v*` per RPC interface version
(`IsIPVersionInRange` on `OBJRPC.ipVersion`), so the record the client writes has to be the layout the
firmware reads. `gsp_rpc::AllocMemoryLayout` is that dispatch, and `AllocMemoryHeader` carries it.

Ranges (`g_rpc_private.h:3085-3090`):

| version range | layout | record bytes | `pte_desc` at | `pageArrayGranularity` | `numaNode` |
| --- | --- | --- | --- | --- | --- |
| `0x13010000`–`0x3001FFFF` | `v13_01` | 0x38 | `+0x30` | — | — |
| `0x30020000`–`0x3009FFFF` | `v30_02` | 0x38 | `+0x30` | `+0x2c` | — |
| `>= 0x300A0000` | `v30_0A` | 0x40 | `+0x38` | `+0x2c` | `+0x30` |

Invariants and edge cases:
- `struct pte_desc` is 8 bytes without its flexible array and is 8-byte aligned (`sdk-structures.h:215`), so
  `v30_02` is the same size as `v13_01`: `pageArrayGranularity` lands in the padding `v13_01` already had,
  and the desc does not move. `v30_0A` takes `+0x30` for `numaNode`, which was the desc's slot, so the
  desc moves to `+0x38` and the record is 0x40. Sizes and offsets checked by compiling the three structs
  (`gcc`, offsets of `NV_OFFSETOF`): 0x38/0x38/0x40, desc at 48/48/56, `numaNode` at 48.
- The pte array starts at the record size, not at the desc: the desc header is 8 bytes, `num_ptes` is the
  `length` bitfield at `desc_offset + 2`, so the word at the desc reads `num_ptes << 16` (`idr` stays 0).
- The version comes from the wire, not from the model's release: `rpcSetIpVersion` is called with the
  `NVGMC_SC_VGX_VERSION` key (`0x210`) of the static config the firmware answers (`kernel_gsp.c:9396`), so
  the client's layout follows the firmware, not the driver's own `vgpu_version.h` constants. The model
  stores that value in `Ga10xGsp::rpc_version` (`gsp_gmc::StaticInfo::vgx_version` already decoded it);
  when the key is absent, or the version falls outside every range, the model keeps the `v13_01` layout
  verified from the 580.178.04 binary (`_nv054409rm`) instead of guessing.
- The two fields the newer layouts add are constants for the model's memory lists: `pageArrayGranularity`
  is `RM_PAGE_SIZE` (`rpc.c:3836`, and `memlistConstruct_IMPL` hardcodes the same for a list memdesc,
  `mem_list.c:322`), and `numaNode` is `NV0000_CTRL_NO_NUMA_NODE` (`-1`, `ctrl0000gpu.h:79`) — stock
  overwrites it with `memdescGetNumaNode(pMemDesc)` for a GSP client (`rpc.c:3843`), which gives the same
  value for a memdesc with no node.
- Measured 2026-12-11, this dispatch **does** change what the card receives: the firmware answers the static
  config key `0x210` with `0x300C0000`, which is in the `v30_0A` range, so the record is 0x40 with the desc at
  `+0x38` — not the `v13_01` record the model had been writing for every profile. That is what closed `0x3b`:
  the class-`0x82` registration now answers 0 on the record path (guest log, `record bytes 40`). The earlier
  reading here — that this card runs a `v13_01`-range firmware — was wrong, and the claim that the dispatch
  "changes nothing measurable" is retracted.

## The memory-list classes take a different struct than the record

`resource_list.h:691-711` requires `NV_MEMORY_LIST_ALLOCATION_PARAMS` for `NV01_MEMORY_LIST_SYSTEM`
(`0x0081`), `NV01_MEMORY_LIST_FBMEM` (`0x0082`) and `NV01_MEMORY_LIST_OBJECT` (`0x0083`), so
`rmapiGetClassAllocParamSize` (`resource_desc.c:181`) answers 152 for them and `GSP_RM_ALLOC` carries
`paramsSize = 152`. Offsets measured by compiling `cl84a0.h` (`gcc`, `offsetof`): `hClient` 0, `hParent` 4,
`hObject` 8, `hHwResClient` 12, `hHwResDevice` 16, `hHwResHandle` 20, `pteAdjust` 24, `reserved_0` 28,
`type` 32, `flags` 36, `attr` 40, `attr2` 44, `height` 48, `width` 52, `format` 56, `comprcovg` 60,
`zcullcovg` 64, `pageCount` 68, `heapOwner` 72, `pageArrayGranularity` 76, `guestId` 80, `rangeBegin` 88,
`rangeEnd` 96, `pitch` 104, `ctagOffset` 108, `size` 112, `align` 120, `pageNumberList` 128, `limit` 136,
`flagsOs02` 144, `numaNode` 148.

Before 2026-12-11 the model's `GSP_RM_ALLOC` fallback for these classes wrote 128 bytes at the
`NV_MEMORY_ALLOCATION_PARAMS` offsets, so its values landed in the wrong fields: `flags` in `hObject`,
`attr` in `pteAdjust`, `format` in `type`, `size` in `attr`, the alignment request in `guestId`,
`phys_addr` in `rangeBegin`. `gsp_rpc::MemoryListParams` now writes the authoritative struct; pinned by
`gsp_rpc::tests::memory_list_params_match_the_measured_cl84a0_offsets`.

Invariants and edge cases:
- The struct has no `physAddr`: the pages are `pageNumberList`, an `NvP64`. FINN serializes no memory
  class (`FinnRmApiGetUnserializedSize` has no case for one), so the block crosses raw and the pointer has
  to be readable by GSP-RM. Stock only uses the pointer form when RM handles the alloc locally:
  `NV_RM_RPC_ALLOC_MEMORY` (`rpc.h:126-140`) builds these params for `IS_DCE_CLIENT` and calls
  `AllocWithHandle`, not an RPC; for a GSP client it sends the page array inline in the `ALLOC_MEMORY`
  record instead (`_issuePteDescRpc`, called from all three `rpcAllocMemory_v*`). So the model's params
  route carries no page list, `page_number_list` stays 0, and `rmapiParamsCopyIn` answers
  `NV_ERR_INVALID_ARGUMENT` for a null one (`param_copy.c:36-44`). The record path is the route that can
  carry the pages.
- `align` at `+0x78` is a field, not padding: `COPY_FIELD(align)` in `rmapi_deprecated_allocmemory.c` proves
  it exists. The model's `0x10000` alignment request now has a home; under the old layout it had none.
- `attr` is derived from the OS02 word by the mapping `RmDeprecatedConvertOs02ToOs32Flags` uses
  (`PHYSICALITY` 7:4, `LOCATION` 11:8, `COHERENCY` 15:12 -> `attr` fields 28:27, 26:25, 31:29);
  `memlistConstruct_IMPL`'s FBMEM branch refuses an `attr` without `LOCATION_VIDMEM`, which is field value 0
  (`nvos.h:1076`), so the vidmem word maps to `PHYSICALITY_CONTIGUOUS` only.
- The record path keeps the OS02 word in its `flags` field: `memRegisterWithGsp_IMPL` passes `os02Flags` to
  `NV_RM_RPC_ALLOC_MEMORY` (`mem.c`), so `0x4000_0200` there is the OS02 word, not an NVOS32 flags value.
  The params route keeps it in `flagsOs02` and derives `attr` from it.
- `limit` is the field `memSize` comes from (`mem_list.c:266`), so the params carry `size - 1`, not `size`.

## Change history

- 2026-12-11: measured in the guest after the dispatch landed — RPC version `0x300C0000` (`v30_0A`), record
  bytes 40, every class-`0x82` registration answers 0 on the record path, so `0x3b` no longer occurs and the
  scanout allocation succeeds. The `v13_01` reading in the invariants section is corrected there.

- 2026-12-11: `MemoryListParams` added for the memory-list classes (152 bytes at the `cl84a0.h` offsets),
  `modeset_gsp_register_mem` uses it for its `GSP_RM_ALLOC` fallback instead of the `NVOS32` offsets, and the run
  prints which path answered and the RPC version (`docs/tests/drm-composition-path.md`).
- 2026-12-11: dispatch added to the record encoder (`AllocMemoryLayout`, `from_rpc_version`), the version
  carried from the static config to `Ga10xGsp::rpc_version`, `rm_alloc_memory_contiguous` sized from the
  layout, `gsp_route::modeset_gsp_register_mem` passes it. Pinned by
  `gsp_rpc::tests::alloc_memory_record_layout_follows_the_rpc_version`; measured in the guest —
  [tests/drm-composition-path.md](tests/drm-composition-path.md).
