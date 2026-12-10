use super::*;
use crate::gpu::fb_heap_gmc::{
    reserved_terms, usable_total, BlockLog, PRIV_ACCESS_MAP, RESERVED_WINDOW,
};
use crate::gpu::gsp_gmc::FbRegion;

fn row(base: u64, limit: u64, reserved: u64, tag: u32) -> FbRegion {
    FbRegion {
        base,
        limit,
        reserved,
        performance: 0,
        tag,
        support_compressed: true,
        support_iso: true,
        protected: false,
    }
}

const KIB: u64 = 1024;

#[test]
fn fill_writes_the_block_from_the_models_rows_and_blocks() {
    // the model's five rows as the A6000 guest logged them (docs/tests/fb-stats.md)
    let rows = [
        row(0, 0xb4fffff, 185_344 * KIB, TAG_NONE),
        row(0xb500000, 0xb32b2ffff, 0, TAG_NONE),
        row(
            0xb32b30000,
            0xb35a8ffff,
            48_512 * KIB,
            TAG_GSP_RM_RESERVED_HEAP,
        ),
        row(0xb35a90000, 0xb35afffff, 448 * KIB, TAG_GSP_RM_RESERVED),
        row(0xb35b00000, 0xb3f3fffff, 156_672 * KIB, TAG_GSP_CARVEOUT),
    ];
    let mut p = [0u8; PARAMS_BYTES];
    let mut log = BlockLog::new();
    log.record(12, 0xb5e0000, 0x5000); // one CONTEXT_BUFFER block
    let heap = 142_080 * KIB;
    // the kernel path passes `usable_total` (the row less the reserved window), which is what the guest run used,
    // so the test pins the same shape, not the row size
    let terms = reserved_terms(usable_total(&rows, RESERVED_WINDOW), PRIV_ACCESS_MAP);

    assert_eq!(
        cpu_part(&mut p, &rows, RESERVED_WINDOW, heap, &terms, &log),
        status::OK
    );
    assert_eq!(rd64(&p, TOTAL), 47_173_632 * KIB);
    assert_eq!(rd64(&p, CPU_ENTRY + ENTRY_RESERVED), RESERVED_WINDOW);
    assert_eq!(rd64(&p, CPU_ENTRY + ENTRY_RESERVED_HEAP), heap);
    assert_eq!(
        rd64(&p, CPU_ENTRY + ENTRY_RESERVED_HEAP_FREE),
        heap - 0x5000
    );
    // CONTEXT_BUFFER is entry 1 (tag 12), ACCESS_MAP entry 6 (17), PAGE_PTE entry 18 (29)
    let ctx = CPU_ENTRY + OWNER_TABLE + OWNER_INFO_BYTES;
    assert_eq!(rd64(&p, ctx + ALLOC_SIZE), 0x5000);
    assert_eq!(rd32(&p, ctx + NUM_BLOCKS), 1);
    assert_eq!(rd64(&p, ctx + RSVD_SIZE), 39_936 * KIB);
    let pte = CPU_ENTRY + OWNER_TABLE + 18 * OWNER_INFO_BYTES;
    assert_eq!(rd64(&p, pte + RSVD_SIZE), 97_084 * KIB); // measured 2026-12-10 in the model arm's guest
                                                         // an untagged block would land in the last entry
    let last = CPU_ENTRY + OWNER_TABLE + (MAX_OWNER - 1) * OWNER_INFO_BYTES;
    assert_eq!(rd64(&p, last + ALLOC_SIZE), 0);

    assert_eq!(gsp_carveout(&mut p, &rows), Some(156_672 * KIB));
    os_and_misc(&mut p, &rows, RESERVED_WINDOW, heap);
    assert_eq!(rd64(&p, MISC_RESERVED), 185_344 * KIB);
    assert_eq!(rd64(&p, OS), 46_640_384 * KIB);
}

#[test]
fn missing_tagged_row_returns_generic() {
    let rows = [row(0, 0xb4fffff, 185_344 * KIB, TAG_NONE)];
    let mut p = [0u8; PARAMS_BYTES];
    let log = BlockLog::new();
    let terms = reserved_terms(185_344 * KIB, 0);
    // the two CPU rows are the model's own additions; without them the original asserts
    assert_eq!(cpu_part(&mut p, &rows, 0, 0, &terms, &log), status::GENERIC);
    assert_eq!(gsp_carveout(&mut p, &rows), None);
}
