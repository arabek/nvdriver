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
- For the GA102 leg this dispatch changes nothing measurable: the card runs the 580.178.04 GSP-RM, whose
  version is in the `v13_01` range, so the model already sent the layout that firmware reads. The dispatch
  matters for a release whose firmware reports `>= 0x300A0000`, e.g. 620.85.02 (`vgpu_version.h:33-34`,
  `0x300C0000`).

## Change history

- 2026-12-11: dispatch added to the record encoder (`AllocMemoryLayout`, `from_rpc_version`), the version
  carried from the static config to `Ga10xGsp::rpc_version`, `rm_alloc_memory_contiguous` sized from the
  layout, `gsp_route::modeset_gsp_register_mem` passes it. Pinned by
  `gsp_rpc::tests::alloc_memory_record_layout_follows_the_rpc_version`; measured in the guest —
  [tests/drm-composition-path.md](tests/drm-composition-path.md).
