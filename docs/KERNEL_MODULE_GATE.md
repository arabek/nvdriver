# Kernel-module gate (`tools/check_kernel_module.py`)

Static checks on the built diagnostic module; no hardware access, no load. It runs at the end of every
`make modules` and fails the build, and it is one step of `tools/validate_all.sh`.

## What it reads, and from which file

Two different artifacts, so a green run needs both to be current:

- **The Rust object** (`kernel-open/nvidia/nv-rust.o_binary`) — `objdump -dr` for the codegen rules (SIMD/x87,
  NEON, x18 under SCS, rethunk/retpoline/SLS return shapes, unwind sections, per-function stack, dynamic RSP
  subtraction, RSP redzone references, `endbr64` at data-relocation targets) and for the `memcpy`/`memset`/
  `memmove` rule. The call rule is judged on the object only, because the thin C adapters in the `.ko`
  legitimately call the kernel's copies.
- **The linked module** (`kernel-open/nvidia_rs.ko`) — `readelf -rW` for the GOT relocations, `nm -u` for
  unresolved private or Rust-runtime symbols, `modinfo` for the module name and aliases. `--object-only` skips
  these.

So `make -C src/nvidia all` alone is not enough: it rebuilds the object and leaves a stale `.ko`, and the
GOT/undefined/name checks report the previous link (measured 2026-12-10: object clean, module still failing).
Relink with `make modules` from the repo root; `make -C kernel-open modules` has no such rule.

## The inline-copy threshold

A whole-struct copy or fill larger than LLVM's inline threshold lowers to a `memcpy`/`memset` call, which the
gate refuses. The threshold value is LLVM's own and is not pinned by this repo, so do not assume a size; the
measured points on this tree are a 16-byte copy lowered inline, and a 640-byte region-array copy and the 744-byte
`StaticInfo` copy lowered to calls. The rule that follows: a struct that can grow past the threshold is filled
through a destination parameter (`out: &mut T`) with field-wise `black_box` stores — never built and returned,
which forces a copy. That is why `ga10x_gsp::copy`/`zero`/`copy_region`/`copy_static` exist, and why
`parse_static_info` and `static_info_for_ga10x` take a destination instead of returning a `StaticInfo`.

## Gotchas in the check itself

- Every REL/RELA section counts, `.rela.debug_*` included, so a reference from debug info is refused too.
- Blind spot the script records: a call to a local or hidden definition in the same section resolves without a
  relocation and is not caught. Today's build is safe because `prepare_kernel_archive.py` deletes the
  `compiler_builtins` copies.
- `strlen` is allowed on purpose (`compiler_builtins` strlen is removed so `core::ffi::CStr` binds to the kernel's
  `strlen`, 456fafd2); `CONTRIBUTING.md:18` lists it as forbidden. That disagreement is unresolved — the code
  wins, so a `strlen` call passes the gate.
- Per-function stack is a conservative accounting, not a call-chain proof.
- IBT/rethunk/retpoline/SLS/SCS expectations come from the host kernel config unless `NV_RS_KERNEL_*` forces them;
  `tests/kernel-module-gate/test_gate_cases.py` sets `NV_RS_KERNEL_IBT=1` so a refusal expectation holds on a
  non-IBT host. A green check with IBT not enforced means the rule was skipped, not that the targets resolved.
- A relocation target's identity comes from the ELF tables, not from a printed name: a printed form belonging to
  two entities, a shared truncation or a duplicate full name is refused as unattributable.