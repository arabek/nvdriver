# uvm-pageable-access

**Source:** `src/nvidia/src/uvm/va_space_tests.rs`
(`pageable_access_follows_the_mm_and_hmm_branches`, in the crate; run with
`cargo test --lib pageable_access_follows`).

**Verifies:** the three branches of `uvm_va_space_init_pageable_mem_access_enabled`
(`uvm_va_space.c:189`) as `Environment::open_build` applies them: no system-wide mm association gives
the same environment as the proprietary build; an mm association with `uvm_disable_hmm` or with
confidential computing gives `pageable_memory = false`; an mm association with neither gives true, which
is the HMM branch (`uvm_hmm.c:142` — ATS is not modelled, so it is the only branch the model can satisfy).
It also checks that the same file answers 0 for `UVM_PAGEABLE_MEM_ACCESS` without an mm association and 1
with one, so the flag is what the ioctl reports and not just a field.

This is the flag that decides whether libcuda asks `UVM_PAGEABLE_MEM_ACCESS_ON_GPU` at all, so the
`nr=70` step of the golden depends on it. The replay gate keys an ioctl step on its return value, which
stock's route macro always answers 0, so the flag itself is invisible to the gate; only the step it causes
shows up.

**How to run:**
```sh
cargo test --lib pageable_access_follows
```

**Expected:** 1 test passes.

**Measured (2026-12-08, oldbox):** `test result: ok. 1 passed; 0 failed`.

Live, on the card with the build that has the fix (`CONFIG_MMU_NOTIFIER=y` on kernel 7.3.7-gentoo),
against the stock 620.85.02 golden: `UVM_MM_INITIALIZE` (`nr=75`) answers `00000000` where ours answered
`0x10006` (`NV_WARN_NOTHING_TO_DO`) before, `UVM_PAGEABLE_MEM_ACCESS` (`nr=39`) answers
`pageableMemAccess = 1` where ours answered 0, and `nr=70` is issued at step 101 with flag 1 and status 0
on both sides; the workload replay is 0 divergences. See
[ioctl-capture.md](ioctl-capture.md).
