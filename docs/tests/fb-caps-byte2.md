# FB caps byte 2 (`0x801307`) and the PLC-bug bit

**Source:** `src/nvidia/kernel/gsp_route.rs` `patch_fb_caps_gsp` (kernel crate; verified by the live
A/B, since `cargo test` does not compile `src/nvidia/kernel/`).

**Verifies:** that the `NV0080_CTRL_CMD_FB_GET_CAPS_V2` reply matches what stock's host body computes,
not what GSP-RM reports. Stock has no GSP path for this control: `deviceCtrlCmdFbGetCapsV2_IMPL`
(`mem_mgr_ctrl.c:226-249`) builds the 3-byte table from host state, so two bits must be corrected on
the firmware reply:

- bit `0x02` `VIDMEM_ALLOCS_ARE_CLEARED` — GSP-RM does not own the host PMA scrubber, so the firmware
  omits it (this half is the original reason for the patch, and it is what keeps the userspace
  block-linear scrub off the `Xid 13` path);
- bit `0x08` `PLC_BUG_3046774` — stock sets it only when
  `pKernelMemorySystem->bDisablePlcForCertainOffsetsBug3046774` is true (`mem_mgr_ctrl.c:116-118`), and
  nothing in the open driver ever sets that field: `g_kern_mem_sys_nvoc.c:245-253` initializes it false
  for both variant branches and every other use only reads it. The firmware does report the bit, so the
  patch must clear it.

Byte 2 is otherwise `0x10` `PARTIAL_UNMAP` (bare metal, `!IS_VIRTUAL`), giving `0x12`.

**How to run:**
```sh
sh tools/ioctl_capture/capture_stock.sh run meminfo-ab-stock -- python3 docs/tests/meminfo-ab.py
sh tools/ioctl_capture/capture_stock.sh run meminfo-ab-ours  -- python3 docs/tests/meminfo-ab.py
```

**Measured (2026-12-09, oldbox, RTX A6000, kernel 7.3.7-gentoo):**

```text
before:  stock 0b 81 12,  ours 0b 81 1a
after:   stock 0b 81 12,  ours 0b 81 12
```

`make modules` + `tools/check_kernel_module.py` green after the change (largest_stack 984,
unresolved_code_targets 0). The payload comparison in [meminfo-ab.md](meminfo-ab.md) went from 31
divergences to 29 with this and `0x27b`.

**Still open in the same comparison** (identical input, different answer): `0x20802a0a` CE caps byte 0
for LCE2/LCE3 — stock `e6`/`ea`, ours `e2`/`e2`; `0x20803002` NVLink status (stock populated, ours
zero); `0x20801218` GR ctx buffer size; `0x20801823` BUS info entries 34/41; `0x20801303` FB heap
entries (our allocator's accounting). The CE-caps one is the same missing state as the NVLink one:
stock's `kceGetCeFromNvlinkConfig` sets `SYSMEM_READ`/`SYSMEM_WRITE` only when the NVLink caps report
`SUPPORTED` and `SYSMEM_ACCESS`, and `kceGetSysmemRWLCEs_GV100` assigns them to LCE 2 and LCE 3
(`kernel_ce_gv100_private.h:33-34`) — which is exactly the pair stock reports here, so stock's GA102
has a KernelNvlink that our model does not.
