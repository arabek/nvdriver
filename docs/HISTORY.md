# Work log (append-only)

Entry per change, newest at the bottom. Times are local on the build box.

## 2026-11-30 17:16 — PR #10 review fix 1: version macros in the fixture mocks

PR #10 review (CodeRabbit, comment 4741785453): the KERNEL_VERSION(...) #if guards in
irq_adapter.c:17 and rom_fw_adapter.c:185 are evaluated in the host-fixture builds because
the fixture .c files include those adapters directly, but neither mock defines
LINUX_VERSION_CODE/KERNEL_VERSION — an undefined function-like macro in an #if is a hard
preprocessor error, so the documented "falls to the old-name side" never happens.
Defined both macros in tests/irq-mock/irq_mock.h and tests/rom-fw-mock/rom_fw_mock.h
(LINUX_VERSION_CODE 0, so every >= guard selects the old-name branch that the mocks provide).
Verified: tools/check_irq_mock.sh 20/20; rom-fw fixture C stage preprocesses (the script still
fails at a later Rust stage, crate::pci/crate::timer in src/nvidia/kernel/fifo_ids.rs —
pre-existing on master, not part of this PR, left alone). Scope check: only these two fixture
builds compile guarded sources; pci_adapter.c's guard is inside a fixture-excluded #if block.
Docs: docs/KERNEL_COMPAT.md fixture-mock bullet updated.
