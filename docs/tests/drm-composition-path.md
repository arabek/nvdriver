# DRM composition path — arm 1 run in the guest

Source: [drm-composition-path.sh](drm-composition-path.sh) (the run),
[drm-composition-probe.c](drm-composition-probe.c) (the probe).

## What it verifies

That a commit carrying a blend-mode value reaches the driver's atomic check and the flush path on
both composition paths: the window path (primary plane, crtc enabled through the legacy `SETCRTC`
ioctl) and the cursor path (atomic commit with the `pixel blend mode` property). The probe stages
`premultiplied` and `additive` and each single-property `TEST_ONLY` commit, so it also shows the
cursor plane's property instances are attached, as in
[drm-plane-probe.c](drm-plane-probe.c).

The composition method values themselves are pushed into the pushbuffer and consumed by the GPU, so
they are not readable from user space or from inside the guest. This test can only show that the path
runs without error; the encoding is pinned offline by
[drm-composition-encoding.py](drm-composition-encoding.py).

Expected from the source: `SETCRTC` ok (window pushed with the primary layer's default composition,
`OPAQUE` at depth 8), then the cursor commit accepted for both alpha entries, and
`nv_rs_crtc_atomic_flush` running without error.

## Measured 2026-12-11 — the path is reached, but no scanout buffer can be allocated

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
dumb request 720x400 bpp 32
CREATE_DUMB: Cannot allocate memory
```

The size sweep (smallest first) shows the failure is not a size limit: a 64x64 buffer fails like a
3840x2160 one. With `gsp_route_trace=1` the failing call is the GSP memory registration for the
scanout buffer — the vidmem list is refused, the sysmem lists for the display pushbuffers are not:

```
modeset gsp register_mem (client, mem, class, status) c1d00000 80008 81 0     ... 81 0 (nine of them)
modeset gsp register_mem (client, mem, class, status) c1d00000 90003 82 3b    ... 82 3b (seven of them)
```

`0x3b` = `NV_ERR_INVALID_PARAMETER` (`nvstatuscodes.h`).

So the composition path is not measured: no fb exists, so no commit is staged and the flush path is
never entered. The block is in the memory route, not in the DRM code.

## What the open tree establishes about that call, and what stays unattributed

- `memRegisterWithGsp` is reached only when `attr2` carries `REGISTER_MEMDESC_TO_PHYS_RM_TRUE`
  (`mem.c:433-437`): stock registers a memdesc with GSP only when it was built from an external page
  list. A buffer stock allocates itself goes through the alloc RPC as `NV01_MEMORY_LOCAL_USER`, not as
  a memory list. The model keeps its own kernel-side video heap, so its scanout buffers can only reach
  GSP as a memory list — that is a structural difference, not a wrong parameter.
- The canonical record (`rpcAllocMemory_v30_0A`, `rpc.c:3806`) sends: `flags` = the OS02 conversion of
  attr/attr2 with `_MAPPING _NO_MAP` always, `pteAdjust` = `pMemDesc->PteAdjust`, `format` =
  `memdescGetPteKind(pMemDesc)`, `length` = `pMemDesc->Size`, `pageCount` =
  `memdescGetPteArraySize(pMemDesc, AT_GPU)` (1 for a contiguous memdesc),
  `pageArrayGranularity` = `RM_PAGE_SIZE`, `numaNode` = `NV0000_CTRL_NO_NUMA_NODE`, then the pte desc.
  The model's record matches on flags (`0x40000200` for vidmem), pteAdjust, length, pageCount and the
  desc; its kind for a pitch-layout scanout buffer is 0 (`NV_MMU_PTE_KIND_PITCH`), which is the kind a
  pitch-layout allocation carries, so nothing there is a guess.
- The record size is the open question: `sizeof(rpc_alloc_memory_v30_0A)` is `0x48` with the desc at
  `+0x38`, while the model writes `0x38` with the desc at `+0x30` — the `v13_01` layout, which the open
  tree selects only for ip versions below `0x300A0000` (`g_rpc_private.h:3085-3090`), and which was
  verified from the 580 binary. For the 620 profile the driver's version (`VGX 0x30.0C`,
  `vgpu_version.h:33-34`) lands in the `v30_0A` range. Which layout the firmware on this card reads is
  not established: the sysmem registrations succeed under either reading, because the sysmem branch of
  `memlistConstruct_IMPL` checks no field that the two layouts disagree about.
- No function in the open tree's memory-list alloc path returns `NV_ERR_INVALID_PARAMETER`
  (`memlistConstruct_IMPL` and the `mem_mgr` files were checked line by line); its checks give
  `NV_ERR_INVALID_ARGUMENT`, `NV_ERR_INVALID_CLASS`, `NV_ERR_BUFFER_TOO_SMALL` or
  `NV_ERR_INVALID_STATE`. So `0x3b` comes from the closed GSP firmware's own validation and stays
  unattributed. No code was changed to fit it.

## Blocked

Arm 2 cannot be run for the comparison: no stock `nvidia.ko` exists on the host, and the modules built
in `tmp/open-gpu-kernel-modules-620.85.02/kernel-open` are for an earlier kernel build — the guest
refuses them with `disagrees about version of symbol module_layout` (measured 2026-12-11). Only the
user can rebuild them against the current kernel.

Re-run with `sh docs/tests/drm-composition-path.sh` (arm 1); the probe prints the size sweep and the
run passes `gsp_route_trace=1` so the allocation statuses come out in the log.

Log: `reports/vfio-guest-0000_0e_00_0-rust.log` (overwritten by each run).
