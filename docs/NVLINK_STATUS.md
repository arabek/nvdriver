# NVLink state captured at attach (`src/nvidia/src/gpu/nvlink.rs`, kernel `ga10x.rs`)

**What it is:** the per-GPU `NvlinkState` the kernel side reads from GSP-RM at attach with the two
internal controls stock's host body RPCs before formatting
`NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS` (`0x20803002`):
`..._GET_NVLINK_DEVICE_INFO` (`0x20800a87`, 2136 B) and `..._GET_LINK_AND_CLOCK_INFO`
(`0x20800a93`, 7728 B). `ga10x.rs` `nvlink_capture` fills it; `gsp_route.rs` answers `0x20803002` from
it, and `ga10x_objects.rs` `kernel_view` reads its caps for the copy-engine gate.

**Why the firmware cannot answer the status for us:** `nvlinkCtrlCmdGetNvlinkStatus` reports
`enabledLinks` only when `knvlinkCoreGetRemoteDeviceInfo` returns `NV_OK`; for our session it returns
`NOT_READY`, so the firmware formats an all-zero reply even though it reports the discovered links for
the internal controls. The enabled mask is host state (`KernelNvlink`), not firmware state, so the
kernel must supply it.

**Rules the encoder follows** (`common_nvlinkapi.c` `_getNvlinkStatus`, verified against the measured
stock reply — see [tests/nvlink-status.md](tests/nvlink-status.md)):

- `enabledLinks = registryLinkMask & discoveredLinks` (`kernel_nvlink.c:2312`). For GA102 the chiplib
  ARCH_CONNECTION table enables every discovered link, so the mask equals the discovered mask [O].
  `registry_mask` is the field that records this; if a board's chiplib disables a link it must be set
  there, not in the encoder.
- `bridgeSensableLinks = discoveredLinks` for Turing and later (`knvlinkFilterBridgeLinks_TU102`).
- Per-link `capsTbl`: `VALID` when NVLink is enabled, `SYSMEM_ACCESS`/`SYSMEM_ATOMICS` when the link is
  connected to the system, the P2P bits when it is connected to a peer, `SLI_BRIDGE_SENSABLE` when the
  link is bridge sensable, `POWER_STATE_L0` always, `POWER_STATE_L2` only when
  `bL2PowerStateEnabled` (measured false on the RTX A6000). No link of this board has a remote end, so
  the connection branch never runs and `connected` / `loopProperty` / `remoteDeviceLinkNumber` /
  `remoteDeviceInfo.deviceType` keep the values set before it.
- `nvlinkRefClkSpeedKHz` is the block's ref clock, not a per-link value; `nvlinkRefClkSpeedMhz` comes
  from the entry's `nvlinkReqLinkClockMhz`.

**Derived vs measured:** `discovered_mask`, `nvlpw_mask`, `ip_ver`, `max_links`, `links_per_spigot`,
`ref_clk_khz` and every per-link field are what the firmware answered for this session [O].
`registry_mask` (the chiplib rule) and `l2_power_state` are host-side and set from the measured board.

**CE gate:** `kceGetCeFromNvlinkConfig` (`kernel_ce.c:593`) gives the sysmem read and write LCEs only
when the global caps report `SUPPORTED` + `SYSMEM_ACCESS`; `kceGetSysmemRWLCEs` resolves to
`..._GV100` for GA102 → LCE 2 read, LCE 3 write (`kernel_ce_gv100_private.h:33-34`).
`kmigmgrIsMIGNvlinkP2PSupported` is TRUE while no MIG is enabled, so the gate passes on the GMCAPI path
too; the earlier `!g.gmc()` gate was wrong. Measured: LCE0/1 `e3`, LCE2 `e6`, LCE3 `ea`.

**Layouts:** the R620 entry is 216 bytes with `nvlpwIdx` at `+208`; the R580 entry is 208 bytes and has
no `nvlpwIdx`, and R580 has one mask (`MAX_MASK_SIZE` 1) and no trailing `enabledNvlpwMask`. Field
offsets inside the entry are the same in both, which is what lets one entry writer serve both.
`bSublinkStateInst` is caller input the original never writes, so it survives the zeroing.
