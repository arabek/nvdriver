# GA102 (RTX A6000) against stock 620.85.02 — closing status of the parity leg

Scope: `nvidia_rs` modelled against stock 620.85.02 on GA102, both arms only inside QEMU/KVM guests with the
card passed through vfio-pci (`oldbox`, kernel 7.3.7-gentoo build #8, `0000:0e:00.0`, IOMMU group 34). No host
module is loaded or swapped. The model arm needs `--modparams 'ga10x_gsp_rm=620 compat_chardev_major=1'`.

## What matches, measured in the guests on both arms

- **FB stats control `0x2080132f`**: `total` 47,173,632 KiB, `miscReserved` 185,344 KiB, the reserved window
  192 KiB, and every term of the reserved-heap term list matches stock. The PTE term differs by 84 KiB because
  the model computes it on its own usable row (`usable_total`, the row less the window); the unit tests pin that
  shape, not the row size. Record: [tests/fb-stats.md](tests/fb-stats.md).
- **Device alloc, control-file-only caller**: both arms answer `0x1B` (`NV_ERR_INSUFFICIENT_PERMISSIONS`,
  `device.c:141-148` + `os.c:6465` + `nv.c:6118`), and both answer 0 once the process holds `/dev/nvidia0`.
  The model applies the rule against the probed device-instance table before its attach lookup, because it
  attaches on the node open. Record: [tests/fb-region-info.md](tests/fb-region-info.md).
- **Client alloc**: the parent rule is stock's `rs_client.c:666` (a failing parent lookup is tolerated when
  `hParent` is 0 or the client's own handle).
- **Pair workloads** (`nvidia-smi-L`, `nvidia-smi`, `cuda-basic`, `probe-smi-q`): `41 / 106 / 562 / 180` steps
  in both arms, no divergence except the guest-topology `BUS_GET_INFO` (`0x20801802`) one, which the stock arm
  also shows against the golden. Record: [tests/vfio-pair-ab.md](tests/vfio-pair-ab.md).
- **Capability nodes**: the model reports the `modify_device_files` flag per entry, so userspace creates the
  nodes and the SMC sessions appear. Record: [tests/caps-node-and-device-file-modify.md](tests/caps-node-and-device-file-modify.md).

## Kept as permanent unattributed divergences

Both are numbers only the GSP-RM firmware produces. The RISC-V lane is open now (2026-12-11): patching
`e_flags = 4` (`EF_RISCV_FLOAT_ABI_DOUBLE`) on the extracted inner images opens Ghidra's RISC-V lane, and
`capstone` disassembles them with `CS_ARCH_RISCV` + `CS_MODE_RISCV64 | CS_MODE_RISCVC` — the earlier
"no RISC-V target" line was wrong. The lane still cannot find the builder: the images have no symbol table,
no section names and no `region`/`carveout`/`memmgr` text, and Ghidra's function detection reports
`not_in_procedure` over most of the code, so a struct-offset scan returns only data coincidences.
The table at `0xac6930` that looked like an NVKV key-descriptor table on 2026-12-11 is `chipsetInfo[]`
from `nvcst.h` — its `0x1011/0x1012/0x1013` are chipset enum ids that happen to match the key ids
(record: [tests/fb-region-info.md](tests/fb-region-info.md)). Sweeping the image for the key ids finds none of
them as a code constant, and the `0x2800000` (40,960 KiB) quantity appears at four sites, none inside a
Ghidra-detected procedure, so none can be attributed to the row builder.
Record: [tests/fb-region-constant-scan.md](tests/fb-region-constant-scan.md).

1. **The carveout row, 40,960 KiB** (reported heap difference 40,896 KiB). Stock's tag-1 region is 197,632 KiB,
   the model's row is 156,672 KiB. The open tree's GA102 body (`memmgrInitBaseFbRegions_FWCLIENT`) copies the
   firmware's rows verbatim, so the model's parsed table is the table stock uses; the builder
   (`memmgrInitBaseFbRegionsWithGspCarveout`) has no body in the open tree and is absent from the built module's
   symbol table. Stock's reserved and internal rows cannot be read through `0x20801320` either, which exposes
   only rows that are neither reserved nor internal.
2. **FECS reported alignment `0x10000`** against the model's `0x1000`. The GA102 body of
   `kgraphicsAllocGlobalCtxBuffers` is the GP100 body, which passes the netlist alignment for engine `0x17`
   unchanged to `memdescCreate`, and that alignment is measured `0x1000` on both sides. The open tree therefore
   gives `0x1000`. `CTRL_GR_GET_CTX_BUFFER_INFO` is in the RPC command list (`rpc_global_enums.h:154`, id 144),
   so the reported table can be the firmware's own. Does not change the total. Records:
   [tests/gr-ctx-kernel-measure.md](tests/gr-ctx-kernel-measure.md), [FB_STATS.md](FB_STATS.md).

## Design departures that stay

- The model attaches a GPU to the RM API GPU table on the device-node open, not at probe; stock attaches at
  probe, so its permission rule is always reached after the GPU is already resolved. The permission rule is
  ordered before the attach lookup by the user's decision (2026-12-10), which is what makes the two arms agree
  for a control-file-only caller.
- Block tags are recorded only where the open tree establishes them; everything else reports at entry 200, while
  stock reports it under `UNNAMED_TAG_*` values that cannot be attributed.
- `bufferHandle` in the context-buffer table: stock writes the memdesc pointer, the model has no memdesc object.
  Unresolved by design choice, not by measurement.

## Not closable with the current capture

The BAR1 query count: the capture shim records the control id and status only, so a payload capture would be
needed, and NVML's guard for that section is a global state (`FUN_0177dc80 == 1`) that no ioctl capture shows.
Record: [tests/fb-info-entries.md](tests/fb-info-entries.md).

## DRM-side leg (closed for implementable items, 2026-12-11)

The plane-property rule is implemented and the blend mode now reaches hardware: formats per layer come from
the caps mask, properties are created under stock's conditions, and the composition encoding is pushed on the
window path (`NVC37E_SET_COMPOSITION_CONTROL`/`CONSTANT_ALPHA`/`FACTOR_SELECT`) and the cursor head method.
Measured in the guests after the change: our module warns only on the 4 primary planes, cursor planes have
alpha + pixel blend mode attached, 8 planes, 42 properties; stock's arm re-measured with the fixed run script
and is unchanged (12 planes, 633 properties, primary rotation only, cursor and overlay alpha + blend mode).
The cursor plane's single format is parity (stock's AR24 = `A8R8G8B8`, the model's cursor mask the same).

The end-to-end commit run measures stock reaching the flush path for all three blend-mode entries. Ours now
allocates every scanout buffer the probe asks for and reaches the commit path for the same 3 entries:
`0x3b` was the record layout, not the params struct — the firmware answers the static-config key `0x210` with
`0x300C0000` (`v30_0A`), and the record the version dispatch writes for it (0x40, desc at `+0x38`) is accepted.
What still separated the arms was the commit itself: ours returned `-EIO` when DP link training failed, which
stopped the commit before the composition methods were pushed, while stock logs a training failure and programs
the head anyway ("failing is not an option", `nvkms-hdmi.c:2985-2998`). Fixed to stock's rule — log and
continue — plus the force-retry flag (`FAKE_LINK_TRAINING`, `0x800`, not `FALLBACK_CONFIG`) and the 20-byte FRL
params struct. Arm 1 has not been re-measured with the fix; it needs a rebuild. Stock's decision *whether* to
train at all (`ConnectorImpl::isLinkTrainingNeededForModeset`) needs the DP link state machine the model does
not have, so that stays unimplemented. Details in [DP_LINK_TRAINING.md](DP_LINK_TRAINING.md).
Implemented 2026-12-11: the COLOR_ENCODING and COLOR_RANGE properties stock creates on every plane
(`nvidia-drm-crtc.c:3233-3243`), with the kernel's names confirmed in this tree (`drm_color_mgmt.c:563`, `:582`;
the enum values 0,1,2 and 0,1 from `include/drm/drm_color_mgmt.h:103-113`). The values are inert for the model
because stock maps them only for a YUV format (`nvidia-drm-crtc.c:1386-1397`) and the model's format lists are
single-plane. Stock's vendor properties (input colorspace, CTM, the LUT set, color pipelines) have no path in
the model, so they stay unimplemented. The probe tests both names on every plane; that run is not measured yet.
Two differences are recorded without a code change: the cursor-size limit (stock applies a netlist
`maxCursorSize` at commit, the model tests the encodable maximum 256 in its check), and the composition-mask
error return (stock `WARN_ON`s only and its cursor check has no mask test at all). Details in
[DRM_PLANE_PROPERTIES.md](DRM_PLANE_PROPERTIES.md) and [tests/drm-composition-path.md](tests/drm-composition-path.md).

Connector side, checked 2026-12-11: stock's `mode_valid` (`nvidia-drm-connector.c:617-643`) calls NVKMS's mode
validation (`ValidateDisplayMode`, `kapi/src/nvkms-kapi.c:2639`), which is the EDID range tables plus the DP
bandwidth and DSC check (`nvDPValidateModeEvo`, `nvkms-evo.c:7075`) and the netlist usage bounds — not
implementable from the model's sources; the model has only the core's own EDID filtering. `best_encoder` is not
a divergence: the core falls back to `drm_connector_get_single_encoder` (`drm_atomic_helper.c:136`), and the
model attaches one encoder per connector, so it resolves to the same encoder stock's `nv_detected_encoder`
returns.

What stays open is not implementable from the model's sources: the overlay-plane count (netlist
`numLayers`, no layer-to-window mapping, no window scaling), stock's 26-format netlist table vs the model's
14 single-plane formats, and `validLayerRRTransforms` for rotation (netlist HV-flip). The primary-plane warning
persists because the module has no `.load` hook, which is the deliberate choice. Details:
[DRM_PLANE_PROPERTIES.md](DRM_PLANE_PROPERTIES.md), record [tests/drm-plane-properties.md](tests/drm-plane-properties.md),
cross-check [tests/drm-composition-encoding.md](tests/drm-composition-encoding.md). The end-to-end run of the
composition path (a commit that carries a blend-mode value reaching check and flush) runs on both arms for
all three entries. What is not yet measured is arm 1 *pushing* the methods: before the fix the commit was
refused at DP link training, so the encoding never ran there. Re-measure after a rebuild of `nvidia_rs.ko`;
record [tests/drm-composition-path.md](tests/drm-composition-path.md).

## Re-measuring

```sh
sudo -n python3 tools/vm/run_vfio_pair.py --arms stock,ours --modparams 'ga10x_gsp_rm=620 compat_chardev_major=1'
sudo -n python3 tools/vm/run_vfio_guest.py --driver rust --modparams 'ga10x_gsp_rm=620 compat_chardev_major=1' \
  --cmd '/repo/tmp/fb-region-info'
sh tools/validate_all.sh --offline
```

The pair runner needs `sudo -n` on this machine because the staged guest root is root-owned from earlier runs.

## Change history

- `1c0e3342` — device-alloc permission rule attributed.
- `9cd5405f` — both-arms guest re-run for the device-alloc and pair legs.
- `55e7f336` — FECS alignment attempt, second negative result.
- gate report commit — offline gate on a quiet tree (39 pass, 5 skip, 1965 passed, 0 failed).
- reorder commit — `GpuTable::probed_instance` + the permission check before the attach lookup, with
  `device_permission_rule_runs_before_the_attach_lookup`.
- assertion-move commit — `tests/vm/rmapi_user_test.c:236-240` and `641-643` moved to `0x1B`; gate green
  (39 pass, 5 skip, 1966 passed, 0 failed, no `memcpy`/`memset`/`memmove`, largest stack 984, no GOT
  relocations, IBT enforced).
- 2026-12-10 pair re-run on a quiet tree after the reorder: `41 / 106 / 562 / 180` in both arms, the same single
  `BUS_GET_INFO` divergence — no regression.
- 2026-12-11 — DRM-side item recorded (`docs/DRM_PLANE_PROPERTIES.md`); the "no RISC-V lane" line above was
  corrected, the lane is open and still cannot locate the region builder.
- 2026-12-11 — `0x3b` closed: the RPC version the firmware answers (`0x300C0000`, `v30_0A`) selects the 0x40
  record, and the scanout allocation succeeds. Commit path fixed to stock's rule — a link-training failure is a
  log, not a commit error (`docs/DP_LINK_TRAINING.md`); force-retry flag and FRL params struct corrected.
  Arm 1 not yet re-measured with the fix.
- 2026-12-11 — Color properties implemented (`nv_rs_create_color_properties`): stock's masks, ranges, defaults
and creation order, on every plane including cursor planes; inert for the model because its format lists have no
YUV format. The probe tests `COLOR_ENCODING` and `COLOR_RANGE` on every plane; that run is not measured yet.
