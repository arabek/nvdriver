# Fabric probe control (`0x208001a3`)

**Source:** `src/nvidia/src/gpu/fabric_probe_tests.rs` (in the crate; run with
`cargo test --lib fabric_probe`).

**Verifies:** the two inputs stock reads per GPU and the branches the model can reach:
- `fabricProbeRetryDelay` as `gpu.c:220` sets it — 0 by default, 5 from an NVSwitch, and the registry key
  winning over both, including when the key sets the delay back to 0.
- `gpuFabricProbeIsSupported` (`gpu_fabric_probe.c:2250`) — the delay first, then the `KernelNvlink`
  child for a physical GPU, not needed for a virtual one.
- The reply: `state = UNSUPPORTED` with a zeroed block for the A6000's facts, and stock's degraded branch
  (`state = COMPLETE`, inner `status = NOT_SUPPORTED`) when the probe is supported but the model has no
  probe object. A block under 8 bytes is refused before anything is written.
- That the body runs at both block sizes (580's 56 B and 620.85.02's 320 B), which is the exception in
  `abi::native_body_applies`.

**How to run:**
```sh
cargo test --lib fabric_probe
```

**Expected:** 4 tests pass.

**Measured (2026-12-08, oldbox):** `test result: ok. 4 passed; 0 failed`; `cargo test --workspace`
1932 passed, clippy and `cargo fmt` clean, `make modules` + `tools/check_kernel_module.py` green
(largest_stack 984, functions_without_endbr 2285).

**Measured live (2026-12-08, oldbox, RTX A6000):** with the build that has the change, the `nvidia-smi -q`
probe answers `0x208001a3` at size 320 with status `0x0`, `state = 0` (`UNSUPPORTED`), inner status 0 and a
zeroed block — steps 169 and 170 of `captures/ours/probe-smi-q.jsonl` (the capture re-run 2026-12-08 18:12
with the UVM bridge loaded; the earlier capture had them at 171 and 172). Before the change the same two steps
answered `0x56`. Stock 620.85.02 on the same card answers the same for the same probe, captured the same day
with the stock modules loaded: status `0x0`, `state = 0`, inner status 0, block zeroed
(`captures/stock/probe-smi-q.jsonl`, steps 168 and 169). The two sides agree.
