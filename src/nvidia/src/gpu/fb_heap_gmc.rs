//! The heap the 615.71.09 CPU-RM reports for an AD10x GPU run by GSP-RM (Linux, PMA): `NV2080_CTRL_FB_INFO_INDEX_
//! HEAP_SIZE` is `pmaGetTotalMemory` (mem_mgr_gm107.c `_fbGetFbInfos`), the sum of the PMA regions, and CUDA reports
//! that sum as the device's total memory.
//!
//! How the CPU-RM gets there from GSP-RM's region table (static info `fbRegionInfoParams`):
//! * `memmgrInitBaseFbRegions_FWCLIENT` (mem_mgr_gsp_client.c) copies the regions verbatim, and for GA102 it is the
//!   body the HAL dispatch picks (`g_mem_mgr_nvoc.c:1216`: the only other body is the VF one), so the model parses
//!   the table rather than building it; one with `reserved != 0` is a reserved region as a whole (`bRsvdRegion`),
//!   the others make up `fbUsableMemSize`;
//! * `memmgrStateInitReservedMemory_GM107` (`mem_mgr_gm107.c:961`) subtracts `RM_PAGE_ALIGN_UP(rsvdMemorySize)`
//!   ([`RESERVED_WINDOW`]) from `fbUsableMemSize` and inserts that block as a region, so the terms are computed on
//!   the sum after that subtraction;
//! * `memmgrCalcReservedFbSpace` (mem_mgr.c) sizes the CPU-RM reserved heap with `memmgrCalcReservedFbSpaceHal_GM107`
//!   ([`reserved_heap`]) and books it on the fastest non-reserved, non-protected region large enough to hold it
//!   (`bPreferSlowRegion` is false on Linux, so the slow part joins the fast one);
//! * `memmgrRegionSetupCommon` (mem_mgr_regions.c) splits that block off the top of the region as an internal-heap
//!   region;
//! * `memmgrPmaRegisterRegions` (mem_mgr.c) registers every region that is neither reserved nor internal.
//!
//! [`reserved_heap`] holds the parts of `memmgrCalcReservedFbSpaceHal_GM107` that apply to a GSP client on Linux:
//! the circular buffer (1 MiB, fast), USERD (2 MiB, `memmgrGetUserdReservedFbSpace_GM107`), runlist entries
//! (4096 * 8 * 7 * 2, `_GM107`), small and big page PTEs for the whole usable FB (`!RMCFG_FEATURE_PLATFORM_GSP`;
//! 4 KiB pages, big pages `kgmmuGetMaxBigPageSize_GM107` = `defaultBigPageSize` = 64 KiB for GA102 and AD102
//! (`g_kern_gmmu_nvoc.c:214`; the 128 KiB branch needs the per-address-space registry key, so it is not this path),
//! the maximum context size (`memmgrGetMaxContextSize_
//! AD102` -> `_GA100` -> `_TU102`: 32 MiB with PMA plus 7 MiB for CeUtils; the GA100 100 MiB applies to GSP-RM only),
//! 1 MiB for UVM (`memmgrCalcReservedFbSpaceForUVM_GM107`), the user register access map when the GR ucode
//! supports the privileged access map (`pGpu->userRegisterAccessMapSize`, `gpuInitRegisterAccessMap`, which takes
//! it from the GSP static info), and the MMU fault buffers (0: both are in system memory without confidential
//! compute, `kgmmuFaultBufferGetAddressSpace`); no registry increase, no attribute buffer
//! (`memmgrGetGrHeapReservationSize_b2b553`), no fault method buffers (GSP-RM's). The sum is rounded up to 64 KiB.
//!
//! Measured 2026-12-10 on the RTX A6000 through `NV2080_CTRL_CMD_FB_STATS_GET` (0x2080132f), the only userspace
//! read of the reserved-block log (docs/tests/fb-stats.md): 1,024 / 97,000 / 2,048 / 448 / 39,936 / 512 KiB, and
//! the 1 MiB UVM term that log does not carry; the sum is 141,992 KiB, which rounds to the measured 142,016 KiB
//! heap region. Every term matches the formula with a 64 KiB big page, but only for stock's usable row: stock's
//! `fbUsableMemSize` is 46,741,504 KiB, 41,152 KiB less than the row the model decodes. 192 KiB of that is the
//! reserved window above (the measured tag-2 region). The other 40,960 KiB sits on the carveout row: stock's
//! `NV2080_FB_REGION_TAG_GSP_CARVEOUT` region is 197,632 KiB where the model's row 4 is 156,672 KiB, and nothing in
//! the readable tree produces it — `memmgrReserveVbiosVgaRegions` is a no-op for GA102, `memmgrBlockMemLockedMemory`
//! has only a GA100 body, and `_memmgrEnsureTopRsvdCoversActualTop` returns early for a GSP build and would insert
//! an untagged region, which the measured `miscReserved` (185,344 KiB, exactly the model's row 0) rules out. So the
//! 40,960 KiB stays unattributed; `FB_GET_FB_REGION_INFO` hides reserved and internal rows, so stock's table cannot
//! be read back.
//! On the RTX 4090 (ECC off, region 0x61e0000..0x5f242ffff) stock reports 0x5e6010000 [O], a reserved heap of
//! 0x6240000; the parts above give 0x5dd0000, 0x470000 less.

use crate::gpu::gsp_gmc::FbRegion;

const MIB: u64 = 1 << 20;
const PAGE_64K: u64 = 0x1_0000;

const fn round_up(x: u64, a: u64) -> u64 {
    x.div_ceil(a) * a
}

/// The user register access map size the GSP static info gives for GA102, measured 2026-12-10 in the stock guest
/// through `NV2080_CTRL_CMD_FB_STATS_GET` (docs/tests/fb-stats.md). The term applies when the GR ucode supports the
/// privileged access map (`kgraphicsDoesUcodeSupportPrivAccessMap`), which it does on this card.
pub const PRIV_ACCESS_MAP: u64 = 0x80_000;

/// `pMemoryManager->rsvdMemorySize` for GA102, which `memmgrStateInitReservedMemory_GM107` (`mem_mgr_gm107.c:961`)
/// subtracts from `fbUsableMemSize` and books as a region tagged `NV2080_FB_REGION_TAG_CPU_RM_RESERVED`: the display
/// instance block for a GSP client (0x10000) plus the BAR1 and BAR2 instance blocks (`GF100_BUS_INSTANCEBLOCK_SIZE`
/// = 4096 each) plus the BAR2 page dirs and page tables. Measured 2026-12-10 in the stock guest as 192 KiB
/// (`docs/tests/fb-stats.md`, the tag-2 region); the BAR2 page sizes are not derivable offline, so the value stays
/// an input. 0 where the window is not measured.
pub const RESERVED_WINDOW: u64 = 0x3_0000;

/// `memmgrCalcReservedFbSpaceHal_GM107` for an AD10x GSP client on Linux: the CPU-RM reserved heap (fast + slow)
/// for `usable` bytes of non-reserved video memory, before any capping (which needs a reservation above half of
/// `usable`). `access_map` is `pGpu->userRegisterAccessMapSize` (0 when the ucode does not support the privileged
/// access map).
pub const fn reserved_heap(usable: u64, access_map: u64) -> u64 {
    let fast = MIB; // circular buffer & fudge
    let small_pte = round_up(usable / 0x1000 * 8, 0x1000);
    let big_pte = round_up(usable / PAGE_64K * 8, 0x1000); // kgmmuGetMaxBigPageSize_GM107 = defaultBigPageSize
    let userd = 2 * MIB;
    let runlist = 4096 * 8 * 7 * 2;
    let max_context = 32 * MIB + 7 * MIB;
    let uvm = MIB;
    let fault_buffers = 0;
    let slow =
        userd + runlist + small_pte + big_pte + max_context + uvm + fault_buffers + access_map;
    let (fast, slow) = if fast + slow > usable / 2 {
        // `*rsvdFastSize * fbUsableMemSize / 2 / (*rsvdFastSize + *rsvdSlowSize)`, left to right
        let f = fast.saturating_mul(usable) / 2 / (fast + slow);
        (f, usable / 2 - f)
    } else {
        (fast, slow)
    };
    // !bPreferSlowRegion: everything in the fast region, rounded to 64 KiB
    round_up(fast + slow, PAGE_64K)
}

const fn size(r: &FbRegion) -> u64 {
    r.limit.saturating_sub(r.base).saturating_add(1)
}

/// `fbUsableMemSize`: the whole size of every region whose `reserved` is 0 (`memmgrInitBaseFbRegions_FWCLIENT`;
/// a region with `reserved != 0` is a reserved region as a whole (`bRsvdRegion`) and is out of the usable FB
/// entirely), minus the reserved window `memmgrStateInitReservedMemory_GM107` subtracts.
pub const fn usable_total(regions: &[FbRegion], reserved_window: u64) -> u64 {
    let mut sum = 0u64;
    let mut i = 0usize;
    while i < regions.len() {
        let r = &regions[i];
        if r.reserved == 0 && r.limit > r.base {
            sum = sum.saturating_add(size(r));
        }
        i += 1;
    }
    sum.saturating_sub(reserved_window)
}

/// `pmaGetTotalMemory` after the CPU-RM's region setup: the sum of the non-reserved regions minus the reserved window
/// and the reserved heap carved from one of them. `None` without a usable region. `access_map` and `reserved_window`
/// are the same terms as in [`reserved_heap`] and [`usable_total`].
pub fn pma_total(regions: &[FbRegion], access_map: u64, reserved_window: u64) -> Option<u64> {
    // GSP-RM's region table: a sum past u64 is a table the RM never builds, not a panic in the kernel
    let usable = usable_total(regions, reserved_window);
    if usable == 0 {
        return None;
    }
    let reserve = reserved_heap(usable, access_map);
    // memmgrCalcReservedFbSpace: the fastest non-reserved, non-protected region that holds the reservation (the
    // first of equal performance)
    let mut fast: Option<&FbRegion> = None;
    for r in regions {
        if r.reserved != 0 || r.protected || r.limit <= r.base || size(r) < reserve {
            continue;
        }
        if fast.is_none_or(|f| r.performance > f.performance) {
            fast = Some(r);
        }
    }
    Some(match fast {
        Some(_) => usable - reserve,
        None => usable,
    })
}

#[cfg(test)]
#[path = "fb_heap_gmc_tests.rs"]
mod tests;
