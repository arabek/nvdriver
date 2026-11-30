# Kernel-version compat guards

Conditional compile guards in the `kernel-open` C shims for symbols newer kernels removed.
Branches: `no_llseek_conditional` (the `llseek` law, landed), `kernel_7.3.6_compat` (the rest). All claims below verified against the upstream kernel git + the headers fetched at the tags.

## `llseek` guard

5 `file_operations` sites: `diagnostic.c`, `gpu_owner.c`, `uvm_node.c`, `rmapi_node.c` (x2).
Guard: `#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)` → `no_llseek`. On the ≥6.12 side: `noop_llseek` at `diagnostic.c` and `rmapi_node.c` (x2), `NULL` at `uvm_node.c` and `gpu_owner.c` — see the seek-mode law below. Each file gets `<linux/version.h>`.

- Pre-v6.0: `no_llseek` was a function returning `-ESPIPE`.
- `868941b14441` (v6.0, merged 2022-08-03): `no_llseek` became `#define no_llseek NULL` — the initializer still compiled through v6.11; NULL `.llseek` leaves `FMODE_LSEEK` unset, so `lseek()` still got `-ESPIPE`.
- `cb787f4ac0c2` (v6.12, 2024-09-27): the `#define` was taken out tree-wide — the name is dead on ≥6.12, which broke the module build on the 7.3.6 box.
- `noop_llseek` survived and is exported (in-tree DRM/accel use it), but it **returns `f_pos`** — a successful no-op seek, not `-ESPIPE`. It may only be used where seek mode is already disabled.

## Seek-mode law (which guard side actually changes behavior)

`fs/open.c` (verified at the v6.12 tag and the running 7.3.6 kernel): `FMODE_LSEEK` be set for every file at open, then cleared if `.llseek` be NULL; `nonseekable_open()` clears it regardless of handler. `vfs_llseek` returns `-ESPIPE` when `FMODE_LSEEK` be clear and only dereferences `f_op->llseek` when it be set, so a NULL handler is safe. On v5.15 `FMODE_LSEEK` be set unconditionally, but `vfs_llseek` falls back to `no_llseek` for a NULL handler — `-ESPIPE` there too. So `no_llseek` (NULL from v6.0) and `NULL` are behaviorally identical; `noop_llseek` differs **only** on nodes whose open path leaves `FMODE_LSEEK` set:

- Nodes calling `nonseekable_open()` in their open callback — `diagnostic.c:78`, `rmapi_node.c:740`, `rmapi_node.c:800` — stay `-ESPIPE` on ≥6.12 whatever handler they name.
- Nodes leaving seek mode enabled — `uvm_node.c` and `gpu_owner.c` (`open_gpu` clears no seek mode) — must take `NULL` on ≥6.12, else `lseek()` succeeds and parity with stock is broken.

## Stock behavior (ground truth, `580.178.04`)

Stock's `file_operations` carry **no `llseek` field at all** → NULL → `-ESPIPE` on every kernel version, on every `/dev/nvidia*` node:
`kernel-open/nvidia/nv.c:236` `nvidia_fops`, `kernel-open/nvidia-uvm/uvm.c:1076` `uvm_fops`, `kernel-open/nvidia-modeset/nvidia-modeset-linux.c:2019` `nvkms_fops`; tags `470.256.02`/`535.104.05`/`550.144.03` show zero `llseek` references in `nv.c`. Stock `nvidia_open` calls no `nonseekable_open()` — our three `nonseekable_open()` nodes reach the same `-ESPIPE` by a different mechanism.

Gotcha: `U no_llseek` in `reports/kernel-module-codegen-validation.json` be **our own** module's undefined-symbol list, NOT stock evidence — it proves nothing about what stock used.

## Other 7.3.6 breakages (`kernel_7.3.6_compat`)

Boundaries be the tag where the old name disappears, not a guess:

| Symbol | Boundary | Site |
|---|---|---|
| `vma->vm_flags` be const | **6.3** (`vm_flags_set`/`vm_flags_clear` absent at v6.2, present at v6.3) | `rmapi_node.c` x4, `uvm_node.c` x1 |
| `MAX_ORDER` → `NR_PAGE_ORDERS` | **6.8** (`mmzone.h`: `MAX_ORDER` at v6.7, gone at v6.8) | `rom_fw_adapter.c` |
| `hrtimer_init` → `hrtimer_setup` | **6.15** (`hrtimer_init` through v6.14; `hrtimer_setup` exists from v6.13) | `nano_timer_adapter.c` |
| `from_timer` → `timer_container_of` | **6.16** (`from_timer` through v6.15, `timer_container_of` first at v6.16) | `nano_timer_adapter.c` |
| `PCI_IRQ_LEGACY` → `PCI_IRQ_INTX` | **6.10** (LEGACY through v6.9, gone at v6.10; INTX exists from v6.8, same bit `1 << 0`) | `irq_adapter.c` x2, via `NV_RS_PCI_IRQ_INTX` |
| `MODULE_IMPORT_NS` argument | **6.13** (v6.12 `__stringify(ns)` takes an identifier; v6.13 `MODULE_INFO(import_ns, ns)` needs a **string literal**) | `dmabuf_p2p.c` |
- The host-fixture builds (`NV_RS_*_HOST_FIXTURE`) don't pull `<linux/version.h>`, so every guard falls to the old-name side there — the mocks must keep `PCI_IRQ_LEGACY` (and the other old names) available, AND must define `LINUX_VERSION_CODE` + `KERNEL_VERSION(a,b,c)` or the `#if` guard fails to preprocess before any branch is chosen (a bare undefined function-like macro in an `#if` is a compile error, not a silent 0). `tests/irq-mock/irq_mock.h` and `tests/rom-fw-mock/rom_fw_mock.h` now define `LINUX_VERSION_CODE 0` + `KERNEL_VERSION`, which keeps the old-name branch. Gotcha: a guard inside a `#if !defined(NV_RS_..._HOST_FIXTURE)` block — `pci_adapter.c:172` — is never evaluated in fixture builds, so it needs no mock macros.

## ENDBR / IBT — the codegen gate after the guards

The 7.3.6 config has `CONFIG_X86_KERNEL_IBT=y` and `CONFIG_OBJTOOL_WERROR=y`. objtool accepts a data relocation to a target it knows is not an IBT target (`insn->noendbr`, `tools/objtool/check.c:4607`), so what it errors on be a data relocation — a function-pointer table or a switch jump table — pointing at an entry without `ENDBR64` (`check.c:4611`), or a switch table it cannot locate at all (`check.c:2083`).

Measured on this tree:
- C shim objects carry ENDBR64 at every entry (kernel CFLAGS `-fcf-protection`): 21 in `uvm_node.o`, 37 in `rmapi_node.o`, 9 in `diagnostic.o`, 58 in `gpu_owner.o`.
- `kernel-open/nvidia/nv-rust.o_binary` had 1674 function entries and **zero** ENDBR64 on stable 1.100.0, which exposes no `-Z cf-protection` and no `-C` codegen option for it. rustc pads only entries it treats as possible indirect targets: with the flag the object has **349 padded of 1667** entries, so internal functions with no indirect reference stay unpadded — that be the hard limit of the flag, no rustc option pads every entry.
- Parity points the same way: the original driver's entries ARE `ENDBR64` (own byte asserts, e.g. `tools/check_bar2_bind_binary.py` asserts `f30f1efac3` = ENDBR64; RET). Emitting ENDBR at our entries be more faithful, not less.
- Runtime trap only for genuine indirect dispatch: direct calls and linker-resolved cross-module calls do not trap; ops-table/callback dispatch does (`owner->callback(...)` in `nano_timer_adapter.c`, `ops->mask(context)` in `irq_adapter.c`). This box's CPU has no `cet` flag in `/proc/cpuinfo`, so nothing traps here today — objtool be the gate that fails.

- Inline `asm!("endbr64")` at a function head be no route: LLVM sinks non-volatile asm, so the instruction landed inside the function, not at its entry (1 ENDBR in the object, 0 at entries).
- Toolchain installed on this box by the captain's order: rustup at `~/.cargo`, nightly 1.102.0, `x86_64-unknown-none` target. `RUSTC` in `utils.mk` be explicit now — `$(or $(shell rustup which rustc),$(shell command -v rustc))` — so the toolchain pinned in `rust-toolchain.toml` be the one that runs. Measured: `rustup which rustc` resolves to the nightly toolchain from both the project root and `src/nvidia`, and `make -k` with no PATH trickery reaches `LD [M] nvidia_rs.ko` with objtool clean; only the strict ENDBR gate check fails. The reason it be explicit: plain `rustc` on PATH here be the system stable 1.100.0 (`~/.cargo/bin` sits behind `/usr/bin`), and it dies with `the option Z is only accepted on the nightly compiler`. A box with no rustup falls back to PATH `rustc` and still fails the flag — that be a limit, not a fix.

Fix landed (captain's order): `-Z cf-protection=branch` **plus `-C jump-tables=no`** in `RUST_KERNEL_FLAGS`, x86 kernel target only (IBT be an x86 CET feature, so the ARM64 branch stays untouched with no BTI), and `rust-toolchain.toml` pinned to `nightly-2026-11-29` — the dated archived nightly that produced the validation report — because the flag be unstable (the moving `nightly` alias can change the codegen the gate measures between runs; dated nightlies are archived toolchains, per the rustup toolchains docs). Measured with that scratch harness: objtool exits 0 on `nv-rust.o_binary`, `nvidia_rs.ko` be produced, `tools/check_kernel_module.py` runs end to end. Jump tables off means switch dispatch becomes decision trees — behaviour unchanged, instruction shape changed, so REA comparisons of dispatch code see a different shape than a jump-table build.

Gate law (`tools/check_kernel_module.py`): the pass/fail condition be the rule objtool actually enforces — every relocation in an **allocatable non-executable** section that resolves to code must point at a function entry that starts with `endbr64`, and at the entry itself (addend 0). The strict every-entry rule stays as an informational count (`functions_without_endbr`), not a pass condition, 'cause rustc cannot satisfy it for functions that are not indirect targets. Counts on the current object: 357 data relocations to code, 0 targets missing a pad, 0 pointing mid-function → gate green; strict count 1332 stays visible.

Resolution covers section symbols, not just labels: objtool's `validate_ibt_data_reloc` resolves every data relocation by `find_insn(sym->sec, sym->offset + addend)`, so a `.text+0x20` style target is a checked code target. The checker records each instruction address during disassembly and resolves section-symbol relocations the same way; the existing zero-addend + `endbr64` checks apply to the resolved target, and only targets that do not resolve to code stay out of the pass condition. Proven on synthetic objects: `.rodata` → `.text+4` (mid-function `nop`) fails the check; the same section at addend 0 on an `endbr64` entry passes. The current object has zero section-symbol relocations, so its numbers did not move.

The `endbr64` pass condition is gated to x86 objects: IBT is an x86 CET feature, so an AArch64 entry never starts with `endbr64` and `make modules` would fail on ARM64 hosts. The checker reads `e_machine` (`readelf -h`) and applies the `endbr64` + zero-addend rule only when the object is x86_64; all other checks stay active on ARM64, and `elf_machine` is in the report. Control proven on a synthetic AArch64 object with a data relocation to a non-`endbr64` entry: gated passes, forced x86 on the same object fails. The strict `endbr64` gate stays an x86 rule, not an IBT generalization for ARM64, where objtool accepts `bti j` landing pads.

The check be proven against objtool on four cases, all in agreement: a function-pointer table with no landing pads → both fail; the same table with `cf-protection=branch` → both pass; a forced switch jump table → objtool errors `can't find switch jump table` and the check flags the 13 mid-function data relocations; the current object → both pass. Two parsing gotchas that bit during this work and be worth rememberin': `readelf -SW` prints section number `[18]` as one token but `[ 5]` as two (so flags land in the wrong column), and `readelf` reports warnings as warnings — objtool only exits non-zero with `--werror`, which is what `CONFIG_OBJTOOL_WERROR=y` adds. The gate disassembles with `objdump -dr` (raw names, not demangled) so relocation symbol names match `readelf`'s.
- The allocation bound is NOT identical across the boundary (default configs): v6.7 `MAX_ORDER = 10` (v6.7 `mmzone.h`), so the old `order >= MAX_ORDER` rejects order 10; v6.8 sets `MAX_PAGE_ORDER = 10` and `NR_PAGE_ORDERS = MAX_PAGE_ORDER + 1 = 11`, so the new `order >= NR_PAGE_ORDERS` admits order 10 — order 10 is where the two sides differ. The new side matches the v6.8 allocator itself (`order > MAX_PAGE_ORDER`, `free_area[NR_PAGE_ORDERS]`); the old side preserves the exclusive `MAX_ORDER` semantics from the `MAX_ORDER = 11` era, which on a stock v6.7 kernel is already one order stricter than what its allocator accepts (v6.7 `page_alloc.c` checks `order > MAX_ORDER`).

- Reading `vma->vm_flags` stays fine on a const member; only writes need the helpers, so `vm_get_page_prot(vma->vm_flags)` be untouched.
