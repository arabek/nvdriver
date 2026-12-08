# Large RPC record split (`_issueRpcLarge`)

**Source:** `src/nvidia/src/gpu/ga10x_gsp.rs` (`mod tests`, in the crate; run with
`cargo test --lib a_block_bigger_than_one_record`).

**Verifies:** the record sizes `_issueRpcLarge` (`rpc.c:2528`) uses for a message bigger than one queue
record, which the kernel path sends from: the first record is `min(total, maxRpcSize)` bytes with the RPC
header counted, each continuation record at most `maxRpcSize - 32` bytes of data, and a message that fits
one record is not split at all.

**How to run:**
```sh
cargo test --lib a_block_bigger_than_one_record
```

**Expected:** 1 test passes.

**Measured (2026-12-08, oldbox):** `test gpu::ga10x_gsp::tests::a_block_bigger_than_one_record_splits_like_issue_rpc_large ... ok`,
`test result: ok. 1 passed; 0 failed` (re-run 18:35 after clippy asked for `div_ceil` and the snake-case
name; `cargo fmt --all -- --check` and `cargo clippy --workspace --all-targets -- -D warnings` are clean).

**Measured live (2026-12-08, oldbox, RTX A6000):** with the build that has the change, the `nvidia-smi -q`
probe's `0x2080a0a4` (`PERF_VPSTATES_GET_INFO`, block 67396 B = 1956 B past one record, so two records)
answers `0x0` instead of `0x56` (`dmesg`: `gmc pass-through to GSP-RM ... 2080a0a4 10744 0`). The reply is
the same bytes stock's got: the capture's `pout` for that step is identical to the stock capture's over the
64 KiB the shim records (`03000000 ff030000` then zeros, `0a000000` at +36), and the input block is
identical too. Captures: `captures/stock/probe-smi-q.jsonl` step 167 and
`captures/ours/probe-smi-q-fixed.jsonl` step 161.

**Gate (2026-12-08, 18:12):** the probe is the golden's fourth workload now (`probe-smi-q` in
`tools/ioctl_capture/replay_live.sh`); the gate is green on the three older workloads and this step matches
stock. Record: [ioctl-capture.md](ioctl-capture.md).
