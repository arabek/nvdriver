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

**Measured (2026-12-07, oldbox):** 2 passed. The GA102 capture added one deviation, recorded in
`captures/golden/known-gaps.tsv`: `0x2080852f` — stock 620.85.02 served it with params size 844, our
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
  `ampere_smc_sessions_follow_the_capability_then_admin_rule`): the original constructor asks the
  capability framework first (`osRmCapAcquire`) and only falls back to the admin check when that
  framework is absent, which is the branch the stock capture took (`nvidia_caps_root == NULL`, so
  `pOsRmCaps == NULL` -> `NOT_SUPPORTED` -> `rmclientIsAdmin`). nvidia_rs has no cap framework, so the
  admin branch is the only reachable one: admin served, anyone else `INSUFFICIENT_PERMISSIONS` (27).
  The golden proves the monitor session as root (alloc `0xc640` status 0); the config session was never
  called by the captured workloads, so its status is derived from the same branch, not observed.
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

Expected, not measured: the `0xc640` alloc, `0x208f1105` and `0x90e60102` match, leaving only the path
differences — `nvidia-smi-L` 0, `nvidia-smi` 13, `cuda-basic` 1.

