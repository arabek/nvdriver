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
before it touches UVM. `nvidia_rs` publishes `/sys/module/nvidia` as a sysfs link to itself
(`kernel-open/nvidia/rmapi_node.c`, `sysfs_create_link_nowarn`), but nothing publishes a link for the
UVM module (`nvidia_rs_uvm_bridge`), so the check fails, CUDA never opens the UVM device, and the
workload stops after the first few controls. Measured in an isolated mount namespace with a fake
`/sys/module/nvidia_uvm/initstate` (`cuInit: 0`, the workload ran to completion): the divergences are
`nvidia-smi-L` 2, `nvidia-smi` 15, `cuda-basic` 2.

What is left with that check satisfied:

- `alloc class=0xc639` / `0xc640` (`AMPERE_SMC_CONFIG_SESSION`, `AMPERE_SMC_MONITOR_SESSION`): stock
  answered 0, ours `NOT_SUPPORTED` (86). They are in the root class list (`rmapi::gpu` `root_0108`) but
  no alloc handler serves them, so the list promises them and the alloc refuses them.
- `0x208f1105` `NV208F_CTRL_CMD_GPU_VERIFY_INFOROM` and `0x90e60102`
  `NV90E6_CTRL_CMD_MASTER_GET_VIRTUAL_FUNCTION_ERROR_CONT_INTR_MASK`: stock 0, ours 86.
- Path differences, not failed calls: stock called `UVM_PAGEABLE_MEM_ACCESS_ON_GPU` (nr=70) and
  `0x3d0f`, ours did not; ours answered `0x20803401`, `0x20800513`, `0x20802068` and six
  `0x2080a6xx` controls stock never sent, so `nvidia-smi` took a different branch.
