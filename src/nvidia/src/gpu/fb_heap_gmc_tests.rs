use super::*;

fn region(base: u64, limit: u64, reserved: u64, performance: u32) -> FbRegion {
    FbRegion {
        base,
        limit,
        reserved,
        performance,
        tag: 0,
        support_compressed: true,
        support_iso: true,
        protected: false,
    }
}

#[test]
fn rtx4090_reserved_heap_parts() {
    // the RTX 4090's heap region as GSP-RM 615 reported it in trial 615-8
    let usable = 0x5_f243_0000 - 0x61e_0000;
    // PTEs 0x2f62000 + 0x2f6000 (64 KiB big page), 1 + 2 MiB, 448 KiB runlists, 39 MiB contexts, 1 MiB UVM,
    // rounded to 64 KiB. Access map 0: AD10x ucode support for it is not measured.
    assert_eq!(reserved_heap(usable, 0), 0x5dd_0000);
}

#[test]
fn pma_total_carves_the_reservation_from_the_usable_region() {
    let regions = [
        region(0, 0x61d_ffff, 0x61e_0000, 0),
        region(0x61e_0000, 0x5_f242_ffff, 0, 1),
        region(0x5_f243_0000, 0x5_ff3f_ffff, 0xcfd_0000, 0),
    ];
    let usable = 0x5_f243_0000 - 0x61e_0000;
    assert_eq!(pma_total(&regions, 0), Some(usable - 0x5dd_0000));
    // the stock total on this card [O] is 0x5e6010000: 0x470000 not yet accounted (see the module notes)
    assert_eq!(usable - 0x5dd_0000 - 0x5_e601_0000, 0x47_0000);
}

#[test]
fn a6000_region_table_reserves_only_the_row_with_reserved_zero() {
    // The RTX A6000 (GA102) region table as the 620.85.02 GSP-RM reported it, measured 2026-12-10 in the
    // stock and model guests (docs/tests/fb-region-info.md). Only row 1 has `reserved == 0`, so it is the
    // only row in `fbUsableMemSize`, and it is also the row the reservation is carved from.
    let regions = [
        region(0, 0xb4f_ffff, 0xb50_0000, 0),
        region(0xb50_0000, 0x000b_32b2_ffff, 0, 12),
        region(0x000b_32b3_0000, 0x000b_35a8_ffff, 0x2f6_0000, 12),
        region(0x000b_35a9_0000, 0x000b_35af_ffff, 0x70_000, 4),
        region(0x000b_35b0_0000, 0x000b_3f3f_ffff, 0x990_0000, 1),
    ];
    assert_eq!(usable_total(&regions), 0x000b_2763_0000); // 45,686 MiB
                                                          // 1 MiB circular + 0x593c000 small PTE + 0x593000 big PTE (64 KiB page) + 2 MiB USERD + 448 KiB
                                                          // runlists + 39 MiB max context + 1 MiB UVM + 512 KiB access map, rounded to 64 KiB
    assert_eq!(reserved_heap(0x000b_2763_0000, PRIV_ACCESS_MAP), 0x8ac_0000);
    assert_eq!(pma_total(&regions, PRIV_ACCESS_MAP), Some(0x000b_1eb7_0000)); // the heap size the model prints at boot
                                                                              // Measured 2026-12-10 in the stock guest (docs/tests/fb-stats.md): heap 142,016 KiB, PMA total 46,599,488 KiB.
                                                                              // Every term matches the formula, so the 41,088 KiB left here is the region table alone: stock's
                                                                              // `fbUsableMemSize` is 46,741,504 KiB, 41,152 KiB less than the row the model decodes, and the PTE term for
                                                                              // that row is 88 KiB smaller, which rounds to the 64 KiB difference in the heap. The stock table itself is
                                                                              // not readable (the control hides reserved and internal rows), so this stays unattributed.
    assert_eq!(0x000b_1eb7_0000_u64 / 1024 - 46_599_488, 41_088);
}

#[test]
fn no_usable_region_and_no_region_large_enough() {
    assert_eq!(pma_total(&[region(0, 0xfff_ffff, 0x1000_0000, 0)], 0), None);
    // a small FB: the reservation is capped at half the usable memory and still carved from the one region
    assert_eq!(reserved_heap(0x40_0000, 0), 0x20_0000);
    assert_eq!(pma_total(&[region(0, 0x3f_ffff, 0, 0)], 0), Some(0x20_0000));
    // three 20 MiB regions: the reservation is capped at 30 MiB and fits none of them, so nothing is carved
    let mib = 1u64 << 20;
    let three = [
        region(0, 20 * mib - 1, 0, 0),
        region(20 * mib, 40 * mib - 1, 0, 0),
        region(40 * mib, 60 * mib - 1, 0, 0),
    ];
    assert_eq!(reserved_heap(60 * mib, 0), 30 * mib);
    assert_eq!(pma_total(&three, 0), Some(60 * mib));
}
