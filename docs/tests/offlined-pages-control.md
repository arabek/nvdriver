# Offlined-pages control (`0x20801322`)

**Source:** `src/nvidia/src/rmapi/gpu_tests.rs` (in the crate; run with
`cargo test --lib ga102_refuses_offlined_pages`).

**Verifies:** that the GA102 world refuses `NV2080_CTRL_CMD_FB_GET_OFFLINED_PAGES` (2056 B) as stock does.
Both NVOC bodies of the control in 620.85.02 are stubs that return `NV_ERR_NOT_SUPPORTED` and write nothing
(`subdeviceCtrlCmdFbGetOfflinedPages_VF`, `kern_mem_sys_ctrl.c:1661`; the other hal,
`subdeviceCtrlCmdFbGetOfflinedPages_92bfc3`, `g_subdevice_nvoc.h:8519`), so the reply block must come back as
the client sent it — the test fills it with `0xa5` and asserts nothing was written. Before the fix the
dispatch answered `OK` with a zeroed block, sharing one arm with `0x20803083`
(`NV2080_CTRL_CMD_NVLINK_GET_PLATFORM_INFO`), which stock answers `OK`; the arm is now split.

**How to run:**
```sh
cargo test --lib ga102_refuses_offlined_pages
```

**Expected:** 1 test passes.

**Measured (2026-12-08, oldbox):** `test result: ok. 1 passed; 0 failed`; `cargo test --workspace` 1933
passed, clippy and `cargo fmt` clean, `make modules` + `tools/check_kernel_module.py` green (largest_stack
984, functions_without_endbr 2285).

**Live side:** stock 620.85.02 on the A6000 answers `0x56` for this control
(`captures/stock/probe-smi-q.jsonl`, step 142); ours answered `0x0` before the fix. Re-measured with the
fixed build (2026-12-08, 16:22): ours answers `0x56` too, and the number of calls in the probe falls from
three to one, matching stock — NVML stops looping once the control is refused.