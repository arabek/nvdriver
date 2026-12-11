# DRM composition path — both arms in the guest

Source: [drm-composition-path.sh](drm-composition-path.sh) (the run),
[drm-composition-probe.c](drm-composition-probe.c) (the probe).

## What it verifies

That a commit carrying a blend-mode value reaches the driver's atomic check and the flush path on
both composition paths: the window path (primary plane, crtc enabled through the legacy `SETCRTC`
ioctl) and the cursor plane through the atomic ioctl. The probe reads each plane's own format list,
builds the primary fb at the mode size and a cursor-sized fb in the cursor plane's format, then
commits the cursor plane once for every value the blend-mode property exposes.

The pushed method values themselves are written into the pushbuffer and consumed by the GPU, so they
are not readable from user space or from inside the guest. This test shows that the path runs; the
encoding is pinned offline by [drm-composition-encoding.py](drm-composition-encoding.py).

## Arm 2 measured 2026-12-11 — stock's path runs for every entry the property exposes

```
plane 64: formats=26 first AR15
plane 194: formats=1 first AR24
plane 201: formats=26 first AR15
dumb request 640x480 bpp 32 fourcc AR15
dumb request 64x64 bpp 32 fourcc AR24
crtc=200 connector=787 mode=640x480 fb=794 primary_plane=201 cursor_plane=194 cursor_fb=798
SETCRTC (window path): ok
cursor 194: CRTC_ID=21 FB_ID=18 blend=199 alpha=198
cursor blend-mode entries: 3
  0 None
  1 Pre-multiplied
  2 Coverage
cursor TEST_ONLY commit (None = 2): accepted
cursor commit (None = 2): ok
cursor TEST_ONLY commit (Pre-multiplied = 0): accepted
cursor commit (Pre-multiplied = 0): ok
cursor TEST_ONLY commit (Coverage = 1): accepted
cursor commit (Coverage = 1): ok
commit path reached for 3 of 3 entries
```

- The entry values are the kernel's constants (`include/drm/drm_blend.h:30-32`: PREMULTI 0, COVERAGE 1,
  PIXEL_NONE 2); the printed order is the property's order, which is not numeric order.
- Stock's cursor plane advertises one format, AR24 = `A8R8G8B8`; the model's cursor mask is the same
  single format (`modeset_ffi.rs:890`), so the cursor format is parity.
- Every `CREATE_DUMB` size succeeds on stock (64x64 … 1920x1080), so the model's `ENOMEM` is a
  divergence, not a size limit.

## Arm 1 measured 2026-12-11 — blocked before the commit, at the scanout allocation (superseded below)

The card answers again after the power cycle, so the model binds it and the DRM device registers. The
probe gets as far as the connector, then stops at the framebuffer:

```
connector 78: modes=40 connection=1
picked smallest mode 720x400 720x400 from connector 78
CREATE_DUMB sizes (bpp 32):
  64x64: Cannot allocate memory
  256x256: Cannot allocate memory
  640x480: Cannot allocate memory
  1280x720: Cannot allocate memory
  1920x1080: Cannot allocate memory
  720x400: Cannot allocate memory
```

With `gsp_route_trace=1` the failing call is the GSP memory registration for the scanout buffer — the
vidmem list is refused, the sysmem lists for the display pushbuffers are not:

```
modeset gsp register_mem (client, mem, class, status) c1d00000 80008 81 0     ... 81 0 (nine of them)
modeset gsp register_mem (client, mem, class, status) c1d00000 90003 82 3b    ... 82 3b (seven of them)
```

`0x3b` = `NV_ERR_INVALID_PARAMETER` (`nvstatuscodes.h`). No fb exists, so no commit is staged and the
flush path is never entered. The block is in the memory route, not in the DRM code.

Re-measured 2026-12-11 after the record-layout dispatch landed: unchanged. The same seven class-`0x82`
registrations answer `0x3b` (`90003`–`9000f`) and the nine class-`0x81` registrations answer 0, so the
dispatch did not change what the firmware receives — the guest log still shows `GSP-RM 580` for this card,
whose version is in the `v13_01` range, which is the layout the model already sent.

What the open tree establishes about that call, and what stays unattributed:

- `memRegisterWithGsp` is reached only when `attr2` carries `REGISTER_MEMDESC_TO_PHYS_RM_TRUE`
  (`mem.c:433-437`): stock registers a memdesc with GSP only when it was built from an external page
  list. A buffer stock allocates itself goes through the alloc RPC as `NV01_MEMORY_LOCAL_USER`, not as
  a memory list. The model keeps its own kernel-side video heap, so its scanout buffers can only reach
  GSP as a memory list — a structural difference, not a wrong parameter.
- The canonical record (`rpcAllocMemory_v30_0A`, `rpc.c:3806`) sends: `flags` = the OS02 conversion of
  attr/attr2 with `_MAPPING _NO_MAP` always, `pteAdjust` = `pMemDesc->PteAdjust`, `format` =
  `memdescGetPteKind(pMemDesc)`, `length` = `pMemDesc->Size`, `pageCount` =
  `memdescGetPteArraySize(pMemDesc, AT_GPU)` (1 for a contiguous memdesc),
  `pageArrayGranularity` = `RM_PAGE_SIZE`, `numaNode` = `NV0000_CTRL_NO_NUMA_NODE`, then the pte desc.
  The model's record matches on flags (`0x40000200` for vidmem), pteAdjust, length, pageCount and the
  desc; its kind for a pitch-layout scanout buffer is 0 (`NV_MMU_PTE_KIND_PITCH`), which is the kind a
  pitch-layout allocation carries, so nothing there is a guess.
- The record layout is dispatched by the RPC interface version (`g_rpc_private.h:3085-3090`), and the
  model had no version concept at all: it wrote the `v13_01` record for every profile. Sizes and offsets
  checked by compiling the three structs: `v13_01` 0x38 with the desc at `+0x30`, `v30_02` 0x38 with the
  desc still at `+0x30` (`pageArrayGranularity` fills the padding `v13_01` already had), `v30_0A` 0x40 with
  the desc at `+0x38` and `numaNode` at `+0x30`. The model now implements the dispatch
  (`gsp_rpc::AllocMemoryLayout`, `docs/GSP_RPC_RECORD_LAYOUTS.md`) and takes the version from the static
  config the firmware answers (`NVGMC_SC_VGX_VERSION`, `kernel_gsp.c:9396`).
  For this card that changes nothing: the guest log shows the model runs the 580.178.04 GSP-RM on the
  A6000, whose version is in the `v13_01` range, so the record the model already sent is the one this
  firmware reads. The sysmem registrations succeed under either reading, because the sysmem branch of
  `memlistConstruct_IMPL` checks no field the layouts disagree about, so the dispatch is not a candidate
  for `0x3b` here.
- No function in the open tree's memory-list alloc path returns `NV_ERR_INVALID_PARAMETER`
  (`memlistConstruct_IMPL` and the `mem_mgr` files were checked line by line); its checks give
  `NV_ERR_INVALID_ARGUMENT` (0x1f), `NV_ERR_INVALID_CLASS`, `NV_ERR_BUFFER_TOO_SMALL` or `NV_ERR_INVALID_STATE`
  (0x40). So `0x3b` comes from the closed GSP firmware's own validation and stays unattributed. No code was
  changed to fit it.
- Stock's scanout allocation is `nvRmApiAlloc(..., NV01_MEMORY_LOCAL_USER, &memAllocParams)`
  (`nvkms-kapi.c:891`), called from `nvKmsKapiAllocateVideoMemory` (`:761`), and its `attr2` carries only
  `GPU_CACHEABLE_NO` and `ISO_YES` — not `REGISTER_MEMDESC_TO_PHYS_RM` — so the memory is created inside
  GSP-RM from the firmware's FB heap and no memory-list registration happens at all. The model allocates the
  buffer from its own kernel-side heap, so a memory-list registration is the only route it has to tell the
  firmware about it: that is the structural difference, and the vidmem half of it is what the firmware refuses.
- The flags the model sends are the OS02 conversion bit for bit (`nvos.h:192-287`): `0x40000200` =
  `MAPPING_NO_MAP` (field 31:30 = 1) with `LOCATION_VIDMEM` (11:8 = 2) and `PHYSICALITY_CONTIGUOUS` (7:4 = 0);
  `0x40001000` = the same mapping with `LOCATION_PCI` and `COHERENCY_CACHED` (15:12 = 1). Nothing in the
  record is a guess except the record size.

## Cursor size — where each arm applies the limit

Stock's DRM-layer cursor check tests no size: `__nv_drm_cursor_atomic_check` (`nvidia-drm-crtc.c:1724`)
calls `cursor_plane_req_config_update` (`:304`), which returns `-EINVAL` only when the surface is missing.
Measured 2026-12-11: a cursor commit with a 640x480 fb fails with `EINVAL`, the same commit with a 64x64
fb commits — so stock's limit is applied at commit against `paramsAlloc->reply.maxCursorSize`
(`nvkms-kapi.c:514`), whose value for this card is netlist data and cannot be read. The model tests 256 in
its check (`nvidia_rs_drm.c:2703`), which is the encodable maximum
(`NVC67D_HEAD_SET_CONTROL_CURSOR_SIZE_W256_H256`, `clc67d.h:870-875`); stock's value stays unattributed.

Stock also has no composition-mask error return: `validCompModes` is used only to create the property
(`nvidia-drm-crtc.c:3065-3085`), and `plane_req_config_update` `WARN_ON`s for a value outside it without
returning an error, while the cursor plane goes to a check with no mask test at all. The model returns
`-EINVAL` for a mode outside the plane's mask on every plane type (`nvidia_rs_drm.c:2699-2702`). Not
observable through the property, because the property's value set is inside the mask; recorded as a
difference, no code changed.

## Re-measured 2026-12-11 (regression pass) — arm 1 is no longer blocked

Arm 1 now runs the whole path: every `CREATE_DUMB` size ok, `SETCRTC` ok, and all three blend-mode entries
accepted and committed (`commit path reached for 3 of 3 entries`), `plane 35: formats=14 first AR15`,
`plane 37: formats=1 first AR24`. The `0x3b` block above is superseded by the record-layout dispatch, which
answers the class-`0x82` registration with 0 on this card ([../GSP_RPC_RECORD_LAYOUTS.md](../GSP_RPC_RECORD_LAYOUTS.md)).
Arm 2 unchanged: 26-format primary, 1-format cursor, 3 of 3 entries.

## Probe fixes (2026-12-11)

- `DRM_FORMAT_MOD_INVALID` is stock's advertised-list terminator, not an accepted value, and the modifier
  is only validated when `DRM_MODE_FB_MODIFIERS` is set (`nvidia-drm-fb.c:279`, `nvidia_rs_drm.c:2499`), so
  the probe sets the flag and uses `LINEAR`.
- The fb format comes from each plane's own format list, not from an assumed fourcc.
- Every entry the property exposes is committed, instead of assuming values the mask may not include.
- `SRC_*` are 16.16 fixed point, `CRTC_*` are whole pixels (`drm_atomic_helper_check_plane_state` compares
  `src_w >> 16` with `crtc_w` when scaling is not allowed). The probe staged whole pixels, so the kernel check
  rejected the commit before the driver's own check ran.
- The cursor rectangle has to match the cursor fb: `drm_atomic.c:844-861` rejects a source rectangle larger than
  the fb (`-ENOSPC`) and the model's cursor check rejects a rectangle over 256 (`nvidia_rs_drm.c:2703`). The probe
  staged the mode size on the cursor plane, which is not a cursor-sized fb.
- The run script stages stock's own modules from `target/stock-580-kmods` with `cp`: they are raw `.ko`, not the
  kernel's `.ko.gz`, so `gunzip` produced empty files and the stock arm loaded only `nvidia.ko` and had no DRM
  device to open.

## What the run prints now (2026-12-11): which path answered, and the RPC version

`modeset_gsp_register_mem` tries the `ALLOC_MEMORY` record first and only then the `GSP_RM_ALLOC` params
fallback, so the line the log recorded showed only the last status. It now prints the path and both
statuses separately, plus the RPC version the layout dispatch reads:

```
modeset gsp alloc path (path, class, status, record bytes) <0=record|1=params> <class> <status> <record bytes>
modeset gsp rpc version (version, path, record, params) <version> <path> <record status> <params status>
```

The params fallback now sends the struct the memory-list classes require (`MemoryListParams`, 152 bytes at
the `cl84a0.h` offsets; `docs/GSP_RPC_RECORD_LAYOUTS.md`), with `page_number_list` left 0 because a page
list cannot cross as a pointer for a GSP client. Measured:

#### Measured — 2026-12-11, after the record-layout dispatch

Arm 1, guest log for one scanout allocation:

```
nvidia_rs: ga10x: modeset gsp register_mem (client, mem, class, status) c1d00000 90003 82 0
nvidia_rs: ga10x: modeset gsp alloc path (path, class, status, record bytes) 0 82 0 40
nvidia_rs: ga10x: modeset gsp rpc version (version, path, record, params) 300c0000 0 0 0
```

- RPC version `0x300c0000` is in the `v30_0A` range, so the record is 0x40 with the desc at `+0x38` — not the
  `v13_01` record the model had been writing. The record path (path `0`) answered 0; the params fallback was
  never reached. `0x3b` is gone, and the record layout, not the params struct, is what closed it.
- Every `CREATE_DUMB` size the probe requests now succeeds (64x64, 256x256, 640x480, 1280x720, 1920x1080,
  720x400), `SETCRTC` is ok, and arm 1 reaches the commit path for **3 of 3** blend-mode entries — the same
  count as arm 2. Both arms accept `None`, `Pre-multiplied` and `Coverage` in the property's own order.
- The probe's `ok` is the ioctl return, not proof the commit ran. `nv_rs_crtc_atomic_flush` is a void hook: it
  logs a failed commit and cannot propagate it, so the ioctl can return 0 while the driver's commit failed.
  Before the fix arm 1 logged `head 0 flip commit failed (-5)` on every commit, so the composition methods were
  not pushed there.

  Re-measured 2026-12-11 with the fix, arm 1 logs the training failure and the commit continues, and no
  `flip commit failed` line appears in the run:

  ```
  [    4.795386][  T189] nvidia_rs_modeset: head 0 link training failed, commit continues
  cursor 39: CRTC_ID=21 FB_ID=18 blend=44 alpha=43
  cursor blend-mode entries: 3
  cursor TEST_ONLY commit (None = 2): accepted
  cursor commit (None = 2): ok
  cursor TEST_ONLY commit (Pre-multiplied = 0): accepted
  cursor commit (Pre-multiplied = 0): ok
  cursor TEST_ONLY commit (Coverage = 1): accepted
  cursor commit (Coverage = 1): ok
  commit path reached for 3 of 3 entries
  ```

  The composition methods are pushed after that gate, so the commit reached the push for all three entries on
  arm 1 as well. The pushed values themselves are still not readable from user space or from inside the guest;
  the encoding stays pinned offline by [drm-composition-encoding.py](drm-composition-encoding.py). Arm 2 logs
  nothing and commits 3/3, as before. Cause and the parity fix: [../DP_LINK_TRAINING.md](../DP_LINK_TRAINING.md).

## Connector count measured 2026-12-11

Arm 1 lists 4 connectors, exactly one connected — the only one physically connected on this card — and arm 2
lists 4 with one connected. Arm 1 had listed 8, because `kms_query_connectors` made one entry per displayId;
displayIds that share a connector index share a connector, so the group is now one entry. In this run the
connected connector is arm 1's 86 (23 modes) and arm 2's 787 (18 modes); the mode counts still differ, which is
the validation gate, not the count. Rule and measurement: [../DRM_CONNECTORS.md](../DRM_CONNECTORS.md).

## Blocked

Nothing on the DRM side is blocked: both arms run the commit path end to end for all three entries, arm 1
through a training failure that is logged rather than returned. What cannot be shown from inside the guest is
the pushed method value itself, so the encoding is pinned offline instead.

Re-run with `sh docs/tests/drm-composition-path.sh` (both arms; both pass `--no-unload` because the card is
already on `vfio-pci` — see [../VFIO_GUEST_PARITY.md](../VFIO_GUEST_PARITY.md)).

Logs: `reports/vfio-guest-0000_0e_00_0-rust.log` and `-stock.log` (overwritten by each run).
