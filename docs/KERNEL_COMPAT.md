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
- The host-fixture builds (`NV_RS_*_HOST_FIXTURE`) don't pull `<linux/version.h>`, so every guard falls to the old-name side there — the mocks must keep `PCI_IRQ_LEGACY` (and the other old names) available.

## ENDBR / IBT — why the build still fails after the guards

The 7.3.6 config has `CONFIG_X86_KERNEL_IBT=y` and `CONFIG_OBJTOOL_WERROR=y`, so objtool errors any object with a function that can be an indirect-call target but lacks `ENDBR64`; `nvidia_rs.o` is deleted and no `.ko` is produced, so the validation gate cannot be satisfied.

Measured on this tree:
- C shim objects carry ENDBR64 at every entry (kernel CFLAGS `-fcf-protection`): 21 in `uvm_node.o`, 37 in `rmapi_node.o`, 9 in `diagnostic.o`, 58 in `gpu_owner.o`.
- `kernel-open/nvidia/nv-rust.o_binary` has 1674 function entries and **zero** ENDBR64. rustc 1.100.0 (pinned in `rust-toolchain.toml`, stable) exposes no `-Z cf-protection` and no `-C` codegen option for it, so the codegen must emit the instruction itself.
- Parity points the same way: the original driver's entries ARE `ENDBR64` (own byte asserts, e.g. `tools/check_bar2_bind_binary.py` asserts `f30f1efac3` = ENDBR64; RET). Emitting ENDBR at our entries be more faithful, not less.
- Runtime trap only for genuine indirect dispatch: direct calls and linker-resolved cross-module calls do not trap; ops-table/callback dispatch does (`owner->callback(...)` in `nano_timer_adapter.c`, `ops->mask(context)` in `irq_adapter.c`). This box's CPU has no `cet` flag in `/proc/cpuinfo`, so nothing traps here today — objtool be the gate that fails.

Three fix paths, no choice made yet: nightly `-Z cf-protection` (toolchain change), a post-link pass prepending `f3 0f 1e fa` at each `.text.<symbol>` entry (each function is its own section, so the pass is bounded, but relocations and `st_value` must shift by 4), or `OBJECT_FILES_NON_STANDARD := y` for the Rust object to skip objtool (build passes, IBT protection lost for Rust targets). The gate's own check list in `tools/check_kernel_module.py` has no ENDBR check at all.
- `NR_PAGE_ORDERS` be `MAX_PAGE_ORDER + 1`, so `order >= NR_PAGE_ORDERS` be the identical test to the old `order >= MAX_ORDER` — no off-by-one sneaked in.

- Reading `vma->vm_flags` stays fine on a const member; only writes need the helpers, so `vm_get_page_prot(vma->vm_flags)` be untouched.
