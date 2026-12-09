# EDU guest through UEFI (OVMF), not only QEMU's direct loader

**What it verifies:** the same EDU guest booted two ways — QEMU's `-kernel` direct loader and OVMF
(`-drive if=pflash` code + variable store). The guest's memory map comes from the UEFI memory map on the
EFI path, so a run can differ from the loader path; the record is what each path actually produces.

**Run:**

```sh
python3 tools/vm/run_guest.py --efi
python3 tools/vm/run_guest.py --iommu --efi
```

Gate steps `guest_efi` and `guest_iommu_efi` run these when the project-local OVMF copy exists
(`tmp/efi/OVMF_CODE.fd`, `tmp/efi/OVMF_VARS.fd`). The copy is required: the variable store must be
writable, and the installed files under `/usr/share/edk2/OvmfX64/` are read-only for an unprivileged run
— writing to the shared store would change the host's firmware variables. Each run gets its own store
copy (`tmp/efi/OVMF_VARS{-iommu}{-efi}.fd`) so it cannot inherit EFI variables written by the previous
run. The code half stays read-only because OVMF executes it in place.

**Expected:** the same per-result counts as the loader path (144 checks, 457 RM API checks), and
`iommu_dma_domain` equal to the `--iommu` flag. `tests/vm/test_result_gate.py` validates all four recorded
reports, including that an EFI record carries both pflash drives from the project-local copy with the
store writable, and that a loader record claims no firmware drives.

**Measured (2026-12-09, oldbox, kernel 7.3.7-gentoo build #8, `CONFIG_IOMMU_DEFAULT_DMA_STRICT=y`):**

| path | iommu | passed | checks | RM API | `iommu_dma_domain` | E820 entries | reserved entries |
|---|---|---|---|---|---|---|---|
| loader | off | yes | 144, 144 | 457, 457 | false, false | 16 | 8 |
| loader | on | yes | 144, 144 | 457, 457 | true, true | 16 | 8 |
| EFI | off | yes | 144, 144 | 457, 457 | false, false | 26 | 14 |
| EFI | on | yes | 144, 144 | 457, 457 | true, true | 26 | 14 |

The memory map does differ. The EFI map splits the low 1 MiB differently (no `device reserved` slice at
`0x9fc00-0x9ffff`; the whole `0xa0000-0xfffff` is a gap), and reserves the firmware's own regions the
loader path does not: `ACPI NVS` blocks at `0x800000-0x807fff`, `0x80b000-0x80bfff`, `0x811000-0x8fffff`,
plus a reserved block at `0x3f8ed000-0x3fb6cfff`. Top of address space is the same (`0xffffffffff`).

**Not established:** that a different memory layout changes any driver behaviour. The EDU test counts
adapters, page tables and DMA, and does not read the memory map, so equal counts here only show the test
is not sensitive to the layout; the GPU guest runs are where a layout difference could show up.

**Measured on the GPU guests (2026-12-09, build #8):** the same workloads give the same counts on both paths
once the 64-bit window is large enough — see `docs/tests/vfio-pair-ab.md`. With the default 64G window the
EFI guest cannot place the card's 64 GiB BAR1, and that alone changes the outcome: the stock arm's probe
refuses the card and the model's GSP-RM boot is not confirmed. The layout difference by itself (26 vs 16
E820 entries) changed nothing in the EDU test.
