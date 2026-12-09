# Stream-memory-ops control (`0x27b`) and its configuration source

**Source:** `src/nvidia/src/rmapi/client.rs` test `memop_mask_follows_the_registry_property` (in the
crate), plus the live A/B in [meminfo-ab.md](meminfo-ab.md).

**Verifies:** that `NV0000_CTRL_CMD_GPU_GET_MEMOP_ENABLE` (`0x27b`) answers system property `+0x67`,
and that the property comes from the `EnableStreamMemOPs` registry value, not from a hardcoded 0.
Stock reads the key per GPU (`system.c:760-767`) and sets the property only when **bit 0** is 1, so a
value such as 2 leaves the answer 0. The key is fed by the module parameter
`NVreg_EnableStreamMemOPs` — verified from the original 580 runtime symbol table
(`reports/original-live-init-pt-3/kallsyms.txt`, `NVreg_EnableStreamMemOPs [nvidia]`), and from the
stock source's params table entry (`nv-reg.h:1069`).

The A/B captures showed `0x27b` as the first payload divergence: stock answered `1`, ours `0`. The
cause was configuration, not the control body — the host has `NVreg_EnableStreamMemOPs=1` in
`/etc/modprobe.d/nvidia-local.conf`, and `nvidia_rs` had no way to express that configuration.

**How to run:**
```sh
cargo test --lib memop_mask_follows_the_registry_property
# live side, with the parameter set as the stock module is loaded here
NV_RS_DEV_RELOAD_BDF=0000:0e:00.0 sh tools/dev_reload.sh \
    ga10x_gsp_rm=620.85.02 gsp_route_trace=Y NVreg_EnableStreamMemOPs=1
sh tools/ioctl_capture/capture_stock.sh run meminfo-ab-ours-memop1 -- python3 docs/tests/meminfo-ab.py
```

**Measured (2026-12-09, oldbox, RTX A6000, kernel 7.3.7-gentoo):**

```text
stock 620.85.02, NVreg_EnableStreamMemOPs=1:  0x27b status 0 answer 01000000
nvidia_rs before the change (no parameter):    0x27b status 0 answer 00000000
nvidia_rs with NVreg_EnableStreamMemOPs=1:     0x27b status 0 answer 01000000
```

`cargo test --workspace` 1955 passed, 0 failed; `cargo fmt` and clippy clean; `make modules` +
`tools/check_kernel_module.py` green (largest_stack 984, unresolved_code_targets 0). Full
`sh tools/validate_all.sh --offline` on a quiet tree: every step PASS, `live` skipped as intended.
The new export also had to be added to the `--gc-sections` link whitelist in `src/nvidia/Makefile` and
in `tools/vm/build_guest_test.sh`; without it modpost refuses both the module and the guest test.
`/proc/driver/nvidia/params` reports the configured value (`EnableStreamMemOPs: 1`) instead of the
hardcoded `0` it printed before.

**Limitation:** stock's read is `osReadRegistryDword(pGpu, "EnableStreamMemOPs")`, which also honors
`NVreg_RegistryDwords` / `NVreg_RegistryDwordsPerDevice`. `nvidia_rs` reads the module parameter only,
so the key through the registry string is not honored. The answer is configuration-dependent: with the
parameter at 0 both drivers answer 0, so a parity comparison must load both with the same value.
