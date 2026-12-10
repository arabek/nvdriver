//! `NV2080_CTRL_CMD_FB_STATS_GET` (`0x2080132f`): `subdeviceCtrlCmdFbStatsGet_IMPL` (`mem_mgr_ctrl.c:820`), a
//! CPU-RM control (flags `0x8`, no `ROUTE_TO_PHYSICAL`), so the original answers the CPU part itself and gets the
//! GSP entry from the nested `0x2080132a` RPC on the internal client and subdevice (`mem_mgr_ctrl.c:875`).
//!
//! The order of the writes is the original's, because a failure stops it mid-block: `total`, the two CPU rows,
//! `heapGetFree`, the owner table, then the GSP carveout and the nested RPC, then `os` and `miscReserved`. A
//! tagged row that is not in the table returns `NV_ERR_GENERIC` before anything after it is written, and a failing
//! nested RPC returns its status before `os` and `miscReserved`.
//!
//! The model does not build a region table: it parses the firmware's rows (`gpu::fb_heap_gmc`). The two rows the
//! CPU-RM adds to that table itself — the reserved window (`RESERVED_WINDOW`, tag 2) and the reserved heap
//! (`reserved_heap`, tag 3) — are the values `fb_heap_gmc` computes, so they are passed in rather than found in
//! the parsed rows. The block list is the model's own internal-heap allocations.
use crate::gpu::fb_heap_gmc::{
    BlockLog, Terms, MAX_OWNER, OWNER_ACCESS_MAP, OWNER_ATTR, OWNER_CIRCULAR_BUFFER,
    OWNER_CONTEXT_BUFFER, OWNER_MMU_FAULT_BUFFER, OWNER_PAGE_PTE, OWNER_RUNLIST_ENTRIES,
    OWNER_USERD_BUFFER,
};
use crate::gpu::gsp_gmc::FbRegion;
use crate::rmapi::status;
use nv_rs_abi::NvStatus;

/// `sizeof(NV2080_CTRL_CMD_FB_STATS_GET_PARAMS)`
pub const PARAMS_BYTES: usize = 9728;
/// `sizeof(NV2080_CTRL_CMD_RM_FB_STATS_ENTRY)`, and the offset of `gspFbInfo`
pub const ENTRY_BYTES: usize = 4848;
pub const CPU_ENTRY: usize = 32;
pub const GSP_ENTRY: usize = 4880;

// `NV2080_CTRL_CMD_FB_STATS_GET_PARAMS`
const TOTAL: usize = 0;
const OS: usize = 8;
const GSP_CARVEOUT: usize = 16;
const MISC_RESERVED: usize = 24;

// `NV2080_CTRL_CMD_RM_FB_STATS_ENTRY`, and one `NV2080_CTRL_CMD_FB_STATS_OWNER_INFO`
const ENTRY_RESERVED_HEAP: usize = 0;
const ENTRY_RESERVED_HEAP_FREE: usize = 8;
const ENTRY_RESERVED: usize = 16;
const OWNER_TABLE: usize = 24;
const OWNER_INFO_BYTES: usize = 24;
const ALLOC_SIZE: usize = 0;
const NUM_BLOCKS: usize = 8;
const RSVD_SIZE: usize = 16;

/// `NV2080_FB_REGION_TAG` (`ctrl2080fb.h`)
pub const TAG_NONE: u32 = 0;

pub const TAG_GSP_CARVEOUT: u32 = 1;
pub const TAG_CPU_RM_RESERVED: u32 = 2;
pub const TAG_CPU_RM_RESERVED_HEAP: u32 = 3;
pub const TAG_GSP_RM_RESERVED: u32 = 4;
pub const TAG_GSP_RM_RESERVED_HEAP: u32 = 5;

#[inline]
fn rd64(b: &[u8], off: usize) -> u64 {
    u64::from(u32::from_le_bytes([
        b[off],
        b[off + 1],
        b[off + 2],
        b[off + 3],
    ])) | (u64::from(u32::from_le_bytes([
        b[off + 4],
        b[off + 5],
        b[off + 6],
        b[off + 7],
    ])) << 32)
}

#[inline]
fn rd32(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
}

#[inline]
fn wr64(b: &mut [u8], off: usize, v: u64) {
    for (i, byte) in (v as u32).to_le_bytes().iter().enumerate() {
        b[off + i] = *byte;
    }
    for (i, byte) in ((v >> 32) as u32).to_le_bytes().iter().enumerate() {
        b[off + 4 + i] = *byte;
    }
}

#[inline]
fn wr32(b: &mut [u8], off: usize, v: u32) {
    for (i, byte) in v.to_le_bytes().iter().enumerate() {
        b[off + i] = *byte;
    }
}

/// `_dumpFbBlockInfo`'s owner index for one block: `tag - __MIN - 1` inside the range, else the last entry.
pub use crate::gpu::fb_heap_gmc::owner_index;

/// Writes `total` and the CPU entry, in the original's order. The status it returns is what the original would
/// return at that point: `NV_ERR_GENERIC` when one of the two CPU rows is missing.
pub fn cpu_part(
    out: &mut [u8],
    rows: &[FbRegion],
    window: u64,
    heap: u64,
    terms: &Terms,
    log: &BlockLog,
) -> NvStatus {
    if out.len() < CPU_ENTRY + ENTRY_BYTES {
        return status::INVALID_PARAM_STRUCT;
    }
    // `heapGetSize` is the whole framebuffer here: the rows tile it, which is the measured `total`.
    let mut total = 0u64;
    for r in rows {
        total = total.saturating_add(crate::gpu::fb_heap_gmc::region_size(r));
    }
    if window == 0 || heap == 0 {
        return status::GENERIC;
    }
    wr64(out, TOTAL, total);
    wr64(out, CPU_ENTRY + ENTRY_RESERVED, window);
    wr64(out, CPU_ENTRY + ENTRY_RESERVED_HEAP, heap);
    // `heapGetFree`: the heap row less the blocks on it
    let mut allocated = 0u64;
    for b in log.blocks() {
        allocated = allocated.saturating_add(b.bytes);
    }
    wr64(out, CPU_ENTRY + ENTRY_RESERVED_HEAP_FREE, heap - allocated);

    for i in 0..MAX_OWNER {
        let e = CPU_ENTRY + OWNER_TABLE + i * OWNER_INFO_BYTES;
        wr64(out, e + ALLOC_SIZE, 0);
        wr32(out, e + NUM_BLOCKS, 0);
        wr64(out, e + RSVD_SIZE, 0);
    }
    for b in log.blocks() {
        let e = CPU_ENTRY + OWNER_TABLE + owner_index(b.tag) * OWNER_INFO_BYTES;
        wr64(out, e + ALLOC_SIZE, rd64(out, e + ALLOC_SIZE) + b.bytes);
        wr32(out, e + NUM_BLOCKS, rd32(out, e + NUM_BLOCKS) + 1);
    }
    // the reserved-block log, `NV_FB_RSVD_BLOCK_LOG_ENTRY_ADD`, in the order the original adds it
    for (tag, size) in [
        (OWNER_ATTR, terms.attr),
        (OWNER_CIRCULAR_BUFFER, terms.circular),
        (OWNER_PAGE_PTE, terms.page_pte),
        (OWNER_USERD_BUFFER, terms.userd),
        (OWNER_RUNLIST_ENTRIES, terms.runlist),
        (OWNER_CONTEXT_BUFFER, terms.context),
        (OWNER_MMU_FAULT_BUFFER, terms.mmu_fault),
        (OWNER_ACCESS_MAP, terms.access_map),
    ] {
        wr64(
            out,
            CPU_ENTRY + OWNER_TABLE + owner_index(tag) * OWNER_INFO_BYTES + RSVD_SIZE,
            size,
        );
    }
    status::OK
}

/// `gspCarveout`: the `NV2080_FB_REGION_TAG_GSP_CARVEOUT` row. `None` is `NV_ERR_GENERIC`.
pub fn gsp_carveout(out: &mut [u8], rows: &[FbRegion]) -> Option<u64> {
    let r = rows.iter().find(|r| r.tag == TAG_GSP_CARVEOUT)?;
    wr64(out, GSP_CARVEOUT, r.reserved);
    Some(r.reserved)
}

/// `os` and `miscReserved`, which the original writes last: `os` is `total` less every row that is a reserved
/// region or the internal heap, and `miscReserved` is the part of that which carries no tag. The window and heap
/// rows are the model's own additions, carved out of the usable row.
pub fn os_and_misc(out: &mut [u8], rows: &[FbRegion], window: u64, heap: u64) {
    let total = rd64(out, TOTAL);
    let mut subtracted = 0u64;
    let mut misc = 0u64;
    for r in rows {
        if r.reserved == 0 {
            continue;
        }
        let size = crate::gpu::fb_heap_gmc::region_size(r);
        subtracted += size;
        if r.tag == TAG_NONE {
            misc += size;
        }
    }
    wr64(out, OS, total - subtracted - window - heap);
    wr64(out, MISC_RESERVED, misc);
}

#[cfg(test)]
#[path = "fb_stats_tests.rs"]
mod tests;
