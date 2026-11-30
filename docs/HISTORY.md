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

## 2026-11-30 17:20 — PR #10 review fix 2: section-symbol relocations in the gate check

PR #10 review (CodeRabbit, comment 4741785469, minor): tools/check_kernel_module.py resolved a
relocation target only as a function label or a .text.<fn> name, so a section-symbol data
relocation (.text+0x20 style) was never added to data_relocs and bypassed the zero-addend +
endbr64 pass condition. Verified valid: objtool's validate_ibt_data_reloc resolves
find_insn(sym->sec, sym->offset + addend) and would flag such a target; ELF permits section-symbol
relocations to code. Fixed: disassembly now records each instruction address (keyed by section),
code sections are collected from readelf flags, and section-symbol relocations resolve to the
instruction at the addend; the same endbr64/zero-addend checks apply, non-code targets stay
unresolved. Proven on synthetic objects in tmp/gate-verify: mid-function target -> check fails,
entry target with endbr64 -> passes. The current object has no section-symbol relocations, so the
real-object numbers are unchanged (357/0/0, gate green). Docs: gate-law section updated.

## 2026-11-30 17:21 — PR #10 review fix 3: endbr64 requirement gated to x86_64 objects

PR #10 review (CodeRabbit, comment 4741785482, major): the endbr64 + zero-addend relocation rule
applied to every object with no ELF machine check, so any data relocation to a function in an
ARM64 object fails the gate and make modules exits non-zero on ARM64 hosts (the aarch64 build
path in utils.mk is unchanged by the PR, so this failure mode is new in the PR). Verified valid
against the code. Fixed: readelf -h machine field is read and the endbr64 + zero-addend rule is
enforced only for x86_64 objects; all other checks stay active on ARM64. elf_machine added to
the report. Proven: current x86 object unchanged (gate green); synthetic AArch64 object with a
data relocation to a non-endbr entry — gated passes, forced-x86 control on the same object fails.
Docs: gate-law section updated.

## 2026-11-30 17:22 — PR #10 review fix 4: pin the nightly by date

PR #10 review (CodeRabbit nitpick at rust-toolchain.toml line 2, the one nitpick in the review body): channel = "nightly" selects an
updateable channel, not a fixed compiler build, so the ENDBR/jump-table codegen the gate measures
can drift between runs. Pinned to nightly-2026-11-29 - the dated archived nightly that produced
reports/kernel-module-codegen-validation.json on this box (rustc 1.102.0-nightly, commit-hash
2be539647feed020b47ddbf897b8533d2d8d4c46, commit-date 2026-11-29). Unstable-flag support is kept
(dated nightlies are nightlies); the tree will fetch the dated toolchain on the next build
(rustup auto-install or rustup toolchain install nightly-2026-11-29). Docs: toolchain paragraph
updated.

## 2026-11-30 17:24 — Gate follow-up: elf_machine from the Machine line + full verification

Gotcha in the fix 3 implementation: readelf -h prints Magic before Machine, so splitting on the
first colon captured the Magic line as elf_machine. Fixed to match the Machine line. Full
verification pass for the four review fixes: py_compile clean; tools/check_irq_mock.sh 20/20;
rom-fw fixture C stage compiles (-Wall -Wextra -Werror); check_kernel_module.py on the current
object: gate green, numbers unchanged (357/0/0, 1332 informational); regenerated
reports/kernel-module-codegen-validation.json committed (elf_machine now present; module_sha256
reflects the .ko currently on disk). tmp/ added to .gitignore so scratch stays untracked.

## 2026-11-30 2026-11-30 17:38 — PR #10 round-2 comment 4742226583: MAX_ORDER/NR_PAGE_ORDERS is not an identical test

CodeRabbit round 2 (minor, docs/KERNEL_COMPAT.md line 66): the bullet claimed `order >=
NR_PAGE_ORDERS` was the identical test to `order >= MAX_ORDER`. Verified against the tags
(v6.7 and v6.8 mmzone.h, v6.7 page_alloc.c): with default configs v6.7 `MAX_ORDER = 10` so the
old guard rejects order 10, while v6.8 `NR_PAGE_ORDERS = 11` admits order 10. The claim was
wrong; the bullet now states the difference and which side matches which kernel limit. Code
unchanged — the new side is correct for kernels >= 6.8; the old side keeps the exclusive
MAX_ORDER semantics from the MAX_ORDER = 11 era and is one order stricter than stock v6.7's own
allocator check. Docs-only commit.
