# class-list-gmc

**Source:** `src/nvidia/src/gpu/class_list_gmc_tests.rs` (in the crate; run with
`cargo test --lib class_list_gmc`).

**Verifies:** that `chip_db` finds the CPU-RM class database of a chip by its `PMC_BOOT_42` chip id, for
the AD10x chips and for the Ampere chip the profile path now boots (GA102, `0x172`), and that the list the
control answers for the AD102 card is the one stock 615.71.09 answered for it.

The Ampere case is a data test: the class database is the extraction of NVIDIA's own generated lists
(`tools/gmc_class_db.py`, `analysis/driver-profiles/620.85.02/class-db.json`); the engine filter is the same
code the AD10x case exercises, so no stock answer for an Ampere card is claimed here.

**How to run:** `cargo test --lib class_list_gmc`

**Expected:** 5 tests pass.

**Measured (2026-12-07, oldbox):** `test result: ok. 5 passed; 0 failed` — including
`the_620_profile_has_the_ampere_chip_it_boots`.
