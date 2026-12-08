# ioctl-capture

**Source:** `tests/offline/test_ioctl_capture.py` (committed; also builds and runs the C shim).

**Verifies:** the capture shim's record format, `replay_diff.py`'s normalisation, and that every
committed control tsv still matches the golden transcript it names in its header — a dropped row or a
count changed by one must fail and name the command. It does not open GPU devices.

**Run:** `python3 tests/offline/test_ioctl_capture.py`

**Expected:** 5 tests pass.

**Measured (2026-12-07, oldbox, kernel 7.3.7-gentoo):** `Ran 5 tests in 0.162s ... OK`.

## The control-table cross-check

**Source:** `src/nvidia/tests/stock_capture_controls.rs`.

**Verifies:** for every control a stock capture served successfully, the command is a known export and
the size the stock userspace sent equals our table size. Deviations must be listed in
`captures/golden/known-gaps.tsv`; the test fails on a new deviation and on a listed one that no longer
matches, so the gap list cannot drift. It reads every `controls*.tsv` in `captures/golden/`, so each
capture's evidence is checked, not only the newest one.

**Run:** `cargo test --test stock_capture_controls`

**Expected:** 2 tests pass.

**Measured (2026-12-08, oldbox):** 2 passed with ten entries in `captures/golden/known-gaps.tsv`. The
reasons are in that file and in the subsection below; before the probe workload it was one entry,
`0x2080852f` — stock 620.85.02 served it with params size 844, our
580-derived row is 776. It is a GSS-legacy command (bit 15), which the GMCAPI path forwards to GSP-RM
before any table lookup, so the size userspace sends is not compared with a table row there; the same
command answered `NOT_SUPPORTED` (0x56) on the AD107 capture, so that capture had no size to compare.

## The capture itself (evidence, category `[O]`)

Recorded 2026-12-07 on the RTX A6000 (`0000:0e:00.0`, GA102) against the stock open modules 620.85.02
with `tools/ioctl_capture/capture_stock.sh run`, stock `nvidia` + `nvidia-uvm` loaded by `insmod`
(`/etc/modprobe.d/nvdriver.conf` installs `install nvidia /bin/false`, so `modprobe` cannot load them
while the installer's config is in place). Workloads and records: `nvidia-smi -L` 40, `nvidia-smi` 105,
`cuda-basic` 562; all exited 0. Raw `.jsonl` files are not committed (they embed the GPU UUID); the
normalised transcript is `captures/golden/stock-620.85.02.json`.


## The replay gate against the GA102 golden

**Run:** `sh tools/ioctl_capture/replay_live.sh --golden captures/golden/stock-620.85.02.json`
(each golden keeps its own baseline dir, `captures/baseline/<golden-stem>/`). A missing baseline
counts as empty, so the first run reports the divergences instead of failing on the missing file.

**Measured (2026-12-07, oldbox, nvidia_rs loaded with `ga10x_gsp_rm=620.85.02`, GA102):**
`nvidia-smi-L` 6, `nvidia-smi` 19, `cuda-basic` 548 divergences, and `cuInit` returned 999.
No baseline was accepted: `captures/baseline/stock-620.85.02/` is still empty.

**The 548 is one cause, not 548 gaps.** CUDA checks `access("/sys/module/nvidia_uvm/initstate", R_OK)`
before it touches UVM. `nvidia_rs` published `/sys/module/nvidia` as a sysfs link to itself
(`kernel-open/nvidia/rmapi_node.c`, `sysfs_create_link_nowarn`), but nothing published a link for the
UVM module, so the check failed, CUDA never opened the UVM device, and the workload stopped after the
first few controls. Measured in an isolated mount namespace with a fake
`/sys/module/nvidia_uvm/initstate` (`cuInit: 0`, the workload ran to completion): the divergences were
`nvidia-smi-L` 2, `nvidia-smi` 15, `cuda-basic` 2.

**Fix (2026-12-07).** `kernel-open/nvidia/uvm_node.c` publishes `nvidia_uvm` as a sysfs link to the
module, the same shape `rmapi_node.c` uses for `nvidia` — sysfs gives a module no entries it can create
except links, so a link is the only way to answer that check without renaming the module. Measured on
the live host after the module was rebuilt and reloaded: `/sys/module/nvidia_uvm -> nvidia_rs`,
`cuInit: 0`, and the replay measures `nvidia-smi-L` 2, `nvidia-smi` 15, `cuda-basic` 2, the same
numbers the namespace test predicted.

## Re-measured (2026-12-08)

The gate ran against the loaded `nvidia_rs`, but the loaded module was the installed copy from
19:06 (`/lib/modules/7.3.7-gentoo/updates/nvdriver/nvidia_rs.ko`, sha256 `6dce24db`), which is
**before** the SMC and control commits, so those two fixes are not in what was measured. The build with
them is `kernel-open/nvidia_rs.ko` (sha256 `59da2e77`); loading it needs the card free, and the card is
held by a CUDA process.

A tool artifact moved the numbers: the capture records our UVM device as `/dev/nvidia-uvm (deleted)`
(the node was unlinked while the fd was open), and `replay_diff.py`'s node map did not recognize that,
so every UVM step counted as a divergence. `node_kind` now strips the ` (deleted)` suffix. With that, the
same captures measure `nvidia-smi-L` 1, `nvidia-smi` 15, `cuda-basic` 3; the gate as it ran reported 22
and 238 for the last two.

Steps measured against that module: `nvidia-smi-L` 1 (the `0xc640` alloc), `nvidia-smi` 15, `cuda-basic` 3
(the `0x90e60102` status and the missing `UVM_PAGEABLE_MEM_ACCESS_ON_GPU`). No baseline was accepted;
`captures/baseline/stock-620.85.02/` is still empty.

What is left with that check satisfied:

- `alloc class=0xc639` / `0xc640` (`AMPERE_SMC_CONFIG_SESSION`, `AMPERE_SMC_MONITOR_SESSION`): stock
  answered 0, ours `NOT_SUPPORTED` (86). They are in the root class list (`rmapi::gpu` `root_0108`) but
  no alloc handler served them. Implemented 2026-12-07 (`rmapi::gpu` `construct`, test
  `ampere_smc_sessions_follow_the_capability_then_admin_rule`).

  The first version of this entry said the administrator check was the only reachable branch. That was
  wrong. `osRmCapAcquire` (`os.c:5577`) validates the caller's `capDescriptor` — a descriptor for a
  `nvidia-caps` file whose minor is the entry the capability names (`nv_cap_validate_file`,
  `nv-caps.c:512`) — and the administrator check runs only when the capability framework is absent
  (`pOsRmCaps == NULL`). On Linux the framework is registered at module init (`os_nv_cap_init`,
  `nv.c:824`), so the descriptor branch is the reachable one, and the measurement shows it: as the
  invoking user stock answered 0 for the monitor session while ours answered 27.

  Measured offline (`captures/ours/*.jsonl`, `replay_diff.py`, no hardware): as root ours requests
  `0xc639` then `0xc640`; as the normal user both answer 27; masking `/dev/nvidia-caps` in a mount
  namespace removes both allocs; with only `nvidia-cap2` present the config alloc disappears and the
  monitor step matches. Userspace gates each session alloc on opening the matching cap node (`openat`
  then `close`, no read, in the strace), and that fd is the `capDescriptor` it passes.

  Two fixes followed. `tools/bind_dev_nodes.sh` made every cap node 0444 while the driver reports a
  mode per entry (`mig/config` 256 = 0400, `mig/monitor` 292 = 0444), so a non-root caller could open
  the config entry stock reserves to root; the script now takes each entry's own minor and mode
  (`docs/tests/bind-cap-node-modes.md`). On the driver side the constructor now asks
  `OsMemory::acquire_capability`, which is `nv_rs_rmapi_os_cap_fd_matches` in the kernel build
  (`kernel-open/nvidia/rmapi_node.c`), and the administrator check stays only for the
  framework-absent case. The golden proves the monitor session as root (alloc `0xc640` status 0); the
  config session was never called by the workloads captured as the invoking user, so its status is
  derived from the same branch, not observed.
- `0x208f1105` `NV208F_CTRL_CMD_GPU_VERIFY_INFOROM` and `0x90e60102`
  `NV90E6_CTRL_CMD_MASTER_GET_VIRTUAL_FUNCTION_ERROR_CONT_INTR_MASK`: stock 0, ours 86. Both are answered
  from the 580/GV100 observation (`st0=0x56`), which is right for a GV100 and wrong for a GA102. The
  golden records status only and the capture shim does not record the control payload buffer, so the
  response bytes are unproven: the open kernel has no body for `0x208f1105`, and for `0x90e60102` its
  local branch runs only under SR-IOV vGPU, so on a physical GA102 the original sends both to GSP-RM
  (`GSP_RM_CONTROL`) and the values are firmware-derived. Implemented 2026-12-08 in `gsp_route::pre`: the
  route forwards both under the GMCAPI path instead of answering with the GV100 observation, so a
  non-GMCAPI GPU keeps the measured `NOT_SUPPORTED` and the recorded 580 tests stay valid. The values now
  come from the running firmware, so nothing is invented; the live run that proves the status is still
  pending.
- Path differences, not failed calls: stock called `UVM_PAGEABLE_MEM_ACCESS_ON_GPU` (nr=70) and
  `0x3d0f`, ours did not; ours answered `0x20803401`, `0x20800513`, `0x20802068` and six
  `0x2080a6xx` controls stock never sent, so `nvidia-smi` took a different branch.

**Recipe to re-measure once the card is free** (the two fixes are committed but not in the resident
module, so a re-run before loading them measures nothing new):

```sh
sudo rmmod nvidia_rs            # bridges first if loaded: nvidia_rs_drm, nvidia_rs_modeset
NV_BASE_VERSION=620.85.02 ./install.sh
sudo modprobe nvidia_rs ga10x_gsp_rm=620.85.02
sha256sum /lib/modules/7.3.7-gentoo/updates/nvdriver/nvidia_rs.ko   # must read 59da2e77...
ls -l /sys/module/nvidia /sys/module/nvidia_uvm                     # both must be links to nvidia_rs
sh tools/ioctl_capture/replay_live.sh --golden captures/golden/stock-620.85.02.json
```

Expected at the time of writing, not measured then: the `0xc640` alloc, `0x208f1105` and `0x90e60102`
match, leaving only the path differences — `nvidia-smi-L` 0, `nvidia-smi` 13, `cuda-basic` 1. That
prediction is now measured, and the numbers moved: see the next section.

## Measured with the root golden (2026-12-08, oldbox, A6000)

The golden was re-recorded as root (`capture_stock.sh run` with `CAPTURE_SUDO=sudo`, stock 620.85.02
modules built from the cached runfile in `tmp/open-gpu-kernel-modules-620.85.02/kernel-open`), because
the replay gate runs as root and the userspace branch that requests the config session depends on the
uid. Records: `nvidia-smi -L` 41, `nvidia-smi` 106, `cuda-basic` 562; the added steps are exactly
`alloc class=0xc639 status=0` in the first two. The committed control tsv is unchanged by the
re-capture (`controls_tsv.py` output differs only in its header line).

Replay against that golden with the build that has the cap-descriptor check and the
`RS_FLAGS_ALLOC_RPC_TO_PHYS_RM` mirror arm (`runtime_engines=1 pci_target=0000:0e:00.0
ga10x_gsp_rm=620.85.02`):

| workload | divergences | what is left |
|---|---|---|
| `nvidia-smi-L` | 0 | — |
| `nvidia-smi` | 0 | — (11 then: the RUSD gap, now closed, see the next subsection) |
| `cuda-basic` | 0 | — (1 then: the pageable-access flag, now closed, see the last subsection) |

Fixed by this run against the previous baseline: `0xc639` in both `nvidia-smi` workloads,
`0x208f1105` and `0x90e60102` (the mirror arm answers them as GSP-RM does). The cap nodes now carry the
modes the driver reports per entry (`nvidia-cap1` 0400, `nvidia-cap2` 0444, `nvidia-cap4323` 0400), so
the non-root case is right too: as root both sides request the config session, as the invoking user
neither does.

### `0x3d0f` and the RUSD fallback (2026-12-08)

`0x3d0f` (`NV0000_CTRL_CMD_OS_UNIX_MEMACCT_GET_IMPL`) answered a hard-coded `NONE` (0). Stock answers
`memacctActiveImplementation()` (`memacct.c:430`), which is `osCgroupImplementation()` cached once at
first use (`os.c:2224`, `os-interface.c:3523`): on this host the dmem subsys is enabled on the default
hierarchy, so stock answers `IMPL_OS` (2) and NVML issues the control twice instead of once. Reading the
static keys at module init and answering them (`kernel-open/nvidia/rmapi_node.c`
`nv_rs_rmapi_os_cgroup_impl`, stored through `SystemProps.cgroup_impl`) makes the count match: 12 → 11
divergences, `nvidia-smi` 117 steps against the golden's 106.

The 11 left are one cause, not eleven controls. NVML allocs `RM_USER_SHARED_DATA` (`0xde`) with
`polledDataMask = 0x1e` (PERF|MEMORY|POWER|THERMAL), maps the buffer (`NV_ESC_RM_MAP_MEMORY`, `nr=78`),
and reads the polled fields; when a field's `lastModifiedTimestamp` is invalid it falls back to the
control that would have produced it. Stock's buffer is filled by GSP-RM's poller, so stock issues none
of these; ours never fills it, so ours issues exactly the fallbacks for those five mask bits:
`0x20803401` (MEMORY), `0x20802068` (PERF), `0x20800513` (THERMAL), the `0x2080a6xx` PMGR set and
`0x2080a097` (POWER). `nvidia-smi` shows this to the user: power reads `N/A` against ours and `10W`
against stock on the same card. Serving `0xde` on the GA10x path — the buffer, `0x20800afe`
(`INTERNAL_INIT_USER_SHARED_DATA`, `physAddr`) and `0x20800aff` (`SET_DATA_POLL`) — is what closes them;
the profile already carries the facts (`Rusd` in `src/nvidia/src/profile.rs`).

### Serving RUSD on the GA10x path (2026-12-08, measured)

Done, and the 11 are gone. `ga10x::rusd_boot` runs in `memmgrConstruct`'s order: the buffer, then
`0x20800afe` with `bInit = 1` and the buffer's bus address, then `_gpushareddataInitPollingFrequency`'s
poll RPC with `lastPolledDataMask` 0. The buffer is GPU-wide — a GSP client's own `0xde` allocation cannot
make one (`gpushareddataConstruct_IMPL` asserts `!RMCFG_FEATURE_PLATFORM_GSP`) — so it is made at boot and
every `0xde` client shares it. It is coherent system memory (`dma_alloc_coherent`, `__GFP_ZERO`) so GSP's
writes reach a userspace reader of the mapping without a sync, as stock's cached sysmem does.

Measured on oldbox, A6000, after reloading `nvidia_rs` with the build that has the path:

```
nvidia_rs 0000:0e:00.0: ga10x: rusd: buffer token, dma address, poll interval ms 1 1d9ec000 fa 0
```

`nvidia-smi` reads `30% 36C P8 10W / 300W` — power read `N/A` before, so the polled fields now come from
the buffer instead of the fallback controls. Replay against the same golden: `nvidia-smi-L` 0,
`nvidia-smi` 0 (was 11), `cuda-basic` 1, whose one remaining divergence was `nr=70` (see the last
subsection, where it is closed).

The object's size is the profile's `shared_data_bytes`, not a rounded page: `sizeof(NV00DE_SHARED_DATA)` is
3184 = `0xc70`, measured by compiling the release's own `cl00de.h`, and the stock capture shows NVML
mapping exactly `0xc70` with `NV_ESC_RM_MAP_MEMORY` (`nr=78`), so a longer mapping is refused as
`INVALID_LIMIT`. The poll interval is `poll_interval_default_ms` (250) unless the static config brands the
chip Tesla (`poll_interval_tesla_ms` 100); the A6000 is not, and the dmesg line above shows `0xfa`.

The offline test for the `0xde` path is recorded in
[docs/tests/rusd-0xde-shared-backing.md](rusd-0xde-shared-backing.md).

### The `nvidia-smi -q` probe (2026-12-08, measured)

`CAPTURE_SUDO=sudo sh tools/ioctl_capture/capture_stock.sh run ours/probe-smi-q -- timeout 60 nvidia-smi -q`
reaches controls the three replay workloads never ask for: 183 records, 158 control steps, 83 distinct
controls. Nine distinct controls (16 steps) answer `NOT_SUPPORTED` in ours. Read against the 620.85.02 table
(`src/nvidia/src/profile/v620_85_02/tables.rs`) they were taken as GSP-RM's or as table-absent controls; the
stock capture below measures them, and all but `0x2080a0a4` are what stock answers.

`0x2080014b` answered `0x57` (`OBJECT_NOT_FOUND`) three times, which is what the golden shows for the
Inforom objects this card does not have (the Power Management object prints `N/A`).

The one the table reading got wrong was the fabric probe: stock returns `NV_OK` with `state = UNSUPPORTED`
for a GPU whose probe is not supported (`subdevice_ctrl_gpu_kernel.c:3268-3294`, and
`gpuFabricProbeIsSupported` cannot hold on the A6000 because no NVSwitch is detected), while ours refused it
because the size guard only runs a 580 body at 580's size (56 B) and the 620 block is 320 B. NVML prints the
fabric fields from the state, so the printed output is the same either way; the control status is not. See
[docs/FABRIC_PROBE.md](../FABRIC_PROBE.md); the offline test is
[docs/tests/fabric-probe-control.md](fabric-probe-control.md) and both sides are measured there.

### The same probe against the stock blob (2026-12-08, measured)

The golden holds only the three replay workloads, so stock's answer for the probe was not recorded. The same
probe was captured on the same card with the stock 620.85.02 modules loaded
(`CAPTURE_SUDO=sudo sh tools/ioctl_capture/capture_stock.sh run stock/probe-smi-q -- timeout 60 nvidia-smi -q`,
180 records) and diffed step by step against ours: 5 divergences, four of them controls.

| control | stock | ours | reading |
|---|---|---|---|
| `0x20801322` `FB_GET_OFFLINED_PAGES` (2056 B) | `0x56` | `0x0` | both NVOC bodies are stubs returning `NV_ERR_NOT_SUPPORTED` (`kern_mem_sys_ctrl.c:1661`, `g_subdevice_nvoc.h:8519`); ours answered OK. Fixed, and the arm is split from `0x20803083`, which stock answers `OK` at 40 B. Record: [docs/tests/offlined-pages-control.md](offlined-pages-control.md). |
| `0x2080a0a4` `PERF_VPSTATES_GET_INFO` (67396 B) | `0x0` | was `0x56`, now `0x0` | closed: the command is not in the 620 open table, so stock's reply comes from GSP-RM's own table, and the model does forward it — but the block is 1956 B past one queue record and the size guard refused it as `NOT_SUPPORTED`. Stock splits a block that big into continuation records (`_issueRpcLarge`); the model now does the same. Record: [gsp-large-rpc.md](gsp-large-rpc.md), rule in [docs/GSP_LARGE_RPC.md](../GSP_LARGE_RPC.md). |
| `0x20801303` `FB_GET_INFO_V2` (1028 B) | 2 calls | 3 calls | ours issues one extra query; the step gate compares status only, so this is a client-path difference, not a refused control. The dumper in [fb-info-entries.md](fb-info-entries.md) shows ours' three entry sets; the extra one is the BAR1 pair `0x5`/`0x1d` (corrected 2026-12-08 18:12: reading stock's `pin` for its two queries shows `{0x16,0x8,0x9}` and the Conf Compute pair `{0x34,0x33}`, so stock did issue the Conf Compute query and only the BAR1 query is missing there). |
| `0x20801322` | 1 call | 3 calls | ours calls it three times; with the fix the count should fall back to one, which needs the module reloaded to measure. |

The other control steps match, `0x208001a3` included.

**Re-measured with the fixed build (2026-12-08, 16:22):** the module was reloaded with the offlined-pages fix
and the same probe re-captured — 181 records, and the diff against the stock capture drops from 5 divergences
to 2. `0x20801322` now answers `0x56` and the call count fell from three to one, as predicted: NVML stops
looping when the control is refused. What is left is `0x2080a0a4` (the GSP-only control above) and one extra
`0x20801303` call. The entry dumper (record: [fb-info-entries.md](fb-info-entries.md)) shows ours' three
query sets in this workload — `{0x16, 0x8, 0x9}` for the memory section, `{0x5, 0x1d}` for BAR1, and
`{0x34, 0x33}` for Conf Compute — and NVML is the same binary on both sides, the extra step is the BAR1 query:
stock's `pin` for its second query is the Conf Compute pair, so stock issued that one and not the BAR1 one.
`libnvidia-ml` 620.85.02 `nvmlDeviceGetBAR1MemoryInfo` reaches the query only when `FUN_001a7450()` is false
(`FUN_001a6e00(&DAT_0177dc80) == 1` returns NVML_ERROR_NOT_SUPPORTED), and stock printed the BAR1 section
without issuing the query, so the state that decides it is on NVML's side and the capture cannot show it.
Not closed. The step gate compares status only, so it is not a gate failure.

**Re-measured with the link fix loaded (2026-12-08, 17:15):** the same probe re-captured against the stock
capture still gives the same 2 divergences, and the printed output now differs in 12 fields, every one of them
a live reading: timestamp, Time Run and GPU Uptime, Tx and Rx throughput, SW power capping, memory
reserved/used/free, temperature, average and instantaneous power draw. Performance state and clocks read the
same because both sides were idle at capture time, and the PCIe generation and link width now match stock.

The link width had been the one field that was a model answer rather than the card's state. NVML asks
`BUS_GET_INFO` (`0x20801802`) index 0 for the bus type (3), then index 7, which the CPU-RM answers with the
PCIe capability's `+0x10` dword: Link Control in the low half, Link Status in the high half. The model sent the
whole entry list to GSP-RM, and the link control/status group (7, 8, 9, 10, 0x17) is not in `getBusInfos`'
`bSendRpc` list, so index 7 came back 0 and `nvmlDeviceGetCurrPcieLinkWidth` returned 999
(`NVML_ERROR_UNKNOWN`), which `nvidia-smi -q` prints as `Unknown Error`. With the config-space read
implemented, index 7 answers `0x10810140` (speed 1, width 8), NVML returns rc 0 value 8, and `nvidia-smi -q`
prints `Current: 8x`, as stock does. Record:
[pcie-link-control-status.md](pcie-link-control-status.md).

### The probe as the fourth replay workload (2026-12-08, measured)

`nvidia-smi -q` is one of the gate's workloads now (`probe-smi-q`, added to the loop in
`tools/ioctl_capture/replay_live.sh`), so the golden has four workloads and
`captures/golden/controls-620.85.02-ga102.tsv` was regenerated from it: 41 new rows. The first three
workloads are unchanged, and the committed golden is reproducible from the raw captures in
`captures/stock-root/` plus `captures/stock/probe-smi-q.jsonl`.

Ten `known-gaps.tsv` entries came with the new rows, all checked against the 620.85.02 source: `0x208001a3`
(the 620 struct is 320 B, `NV2080_CTRL_GPU_FABRIC_CLIQUE_MAX_SIZE` 32 at `ctrl2080gpu.h:4266`) and
`0x20803083` (40 B, `flags` added at `ctrl2080nvlink.h:2754`) are table-size differences; the eight other
new ones are bit-15 GSS-legacy commands the 620 open source does not define at all, so stock's size is the
size NVML's own struct has and stock's table row is never consulted for them either; `0x90e70102`
(`NV90E7_CTRL_CMD_BBX_GET_TIME_DATA`) is a 620 profile-table row (`profile/v620_85_02/tables.rs:1183`, size
20) that `control_info` does not read. `python3 tests/offline/test_ioctl_capture.py` is 5 tests OK and
`cargo test --test stock_capture_controls` is 2 passed with that list.

Gate measured 2026-12-08 18:12 with `nvidia_rs` and `nvidia_rs_uvm_bridge` loaded: `nvidia-smi-L` 0,
`nvidia-smi` 0, `cuda-basic` 0, `probe-smi-q` 1 — the extra `0x20801303` above — accepted in
`captures/baseline/stock-620.85.02/probe-smi-q.json`. The three older baselines still listed divergences
that no longer happen; the same run rewrote them empty. Re-measured 18:47 with the committed build after
the module was reloaded: the same four numbers, gate exit 0.

`0x205` is not a client-path gap either: the earlier probe capture had ours calling it once against stock's
twice, but that capture ran without `nvidia_rs_uvm_bridge`. With the bridge loaded ours calls it twice and
the count matches stock, so the second call comes from the UVM path. The probe's only remaining difference
is the BAR1 query.

### The UVM pageable-access flag (2026-12-08, measured)

`cuda-basic`'s last divergence was not a missing handler: `UVM_PAGEABLE_MEM_ACCESS_ON_GPU` (`nr=70`) is
implemented, but libcuda never reached it. The branch is the reply of the earlier
`UVM_PAGEABLE_MEM_ACCESS` (`nr=39`), which CUDA asks first: stock answers `pageableMemAccess = 1`, ours
answered 0, so CUDA never asks per GPU.

Stock's value is `va_space->pageable.access_enabled` (`uvm.c:1007`), set once per VA space by
`uvm_va_space_init_pageable_mem_access_enabled` (`uvm_va_space.c:189`): the system-wide mm read, then
`uvm_disable_hmm`, then ATS or `uvm_hmm_is_enabled_system_wide()` (`uvm_hmm.c:142`), which is the same mm
read plus confidential computing. On this host `CONFIG_MMU_NOTIFIER=y`, so the open tree's
`UVM_CAN_USE_MMU_NOTIFIERS()` (`uvm_linux.h:125`) is 1 and the HMM branch holds. The model's runtime
`Environment` carried the proprietary package's values, where that macro is 0, so the answer was 0;
`Environment::open_build` now takes the Kconfig read from the C side at module init (`uvm_node.c`
`nv_rs_uvm_node_init`), and the stock defaults of `uvm_enable_va_space_mm` (1) and `uvm_disable_hmm` (0)
stand because this module does not expose them.

The same flag decides `UVM_MM_INITIALIZE` (`nr=75`): without an mm association stock answers
`NV_WARN_NOTHING_TO_DO` (`0x10006`), which is what ours wrote there before the fix. The step gate records an
ioctl step by its return value, and stock's `__UVM_ROUTE_CMD_STACK` macro always returns 0 and puts the
status in `params->rmStatus`, so a `rmStatus` difference inside the block is invisible to the gate — this
one was the cause of the missing `nr=70`.

Measured with the build that has the fix, against the same golden: `nvidia-smi-L` 0, `nvidia-smi` 0,
`cuda-basic` 0 — `nr=75` answers `00000000` and `nr=39` answers `01000000` in ours, as stock does, and
`nr=70` is now issued at step 101 with `pageableMemAccess = 1` and status 0 on both sides. The offline
test is recorded in [docs/tests/uvm-pageable-access.md](uvm-pageable-access.md).

