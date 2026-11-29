//! Ada Lovelace (`AD102`–`AD107`, arch `0x19`) pre-GSP SM Speed-Select Tensor Core unlock.
//!
//! NVIDIA artificially halves FP16/BF16-to-FP32 accumulate Tensor Core issue rates on consumer
//! GeForce RTX 40-series GPUs relative to RTX 6000 Ada / L40S via SM Speed-Select registers
//! (`SS0` / `SS1`). Community research (`Zagitta/gpu-unlock`, `JustAResearcher/gpu-unlock-ada`,
//! `miounet11/gpuunlock`) showed that writing full-rate speed selectors before GSP locks
//! `FEAT PLM` restores full FP32-accumulate Tensor Core & `IMLA4` throughput.
//!
//! This module implements a strictly opt-in (`unlock_ada_tensor=1`), PLM-guarded pre-GSP
//! override that:
//! 1. Verifies the target silicon is Ada Lovelace (`NV_PMC_BOOT_42` arch `0x19`).
//! 2. Checks that the feature PLM register permits CPU Level-0 writes before touching `SS0`/`SS1`.
//! 3. Writes `SS0 = 0x8888_8888` and `SS1 = 0x0000_0008` and verifies readback.
//! 4. Never touches non-Ada GPUs or cards where PLM is already locked.
use crate::gpu::registers::RegisterIo;

/// `NV_PMC_BOOT_42` (`0x0000_0a00`) architecture field for Ada Lovelace (`AD10x`).
pub const PMC_BOOT_42: u32 = 0x0000_0a00;
pub const ARCH_ADA_LOVELACE: u32 = 0x19;

/// Ada Lovelace SM Speed-Select (`SS0` / `SS1`) and Feature PLM registers (broadcast PRI).
pub const ADA_SM_SPEED_SELECT_0: u32 = 0x0041_9a00;
pub const ADA_SM_SPEED_SELECT_1: u32 = 0x0041_9a04;
pub const ADA_FEAT_PLM: u32 = 0x0011_8040;

/// Level-0 CPU write-enable bit in NVIDIA Priv Level Mask registers (`WRITE_PROTECTION_LEVEL0`).
pub const PLM_WRITE_LEVEL0_ENABLE: u32 = 1 << 4;

/// Full-rate speed selector values (`Zagitta/gpu-unlock`, `gpu-unlock-ada`):
/// - `SS0 = 0x8888_8888`: full-rate FP16/BF16-to-FP32 Tensor Core issue
/// - `SS1 = 0x0000_0008`: full-rate `IMLA4` issue
pub const SS0_FULL_RATE: u32 = 0x8888_8888;
pub const SS1_FULL_RATE: u32 = 0x0000_0008;

/// Outcome of the pre-GSP Ada Lovelace Tensor Core speed-select unlock attempt.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AdaUnlockStatus {
    /// Successfully wrote and verified full-rate `SS0`/`SS1`.
    Unlocked {
        ss0_before: u32,
        ss0_after: u32,
        ss1_before: u32,
        ss1_after: u32,
    },
    /// Speed selectors were already at full-rate values.
    AlreadyUnlocked,
    /// Feature PLM already locked Level-0 writes (e.g., GSP already booted).
    PlmLocked { plm: u32 },
    /// GPU is not Ada Lovelace (`arch != 0x19`).
    UnsupportedArch { arch: u32 },
    /// MMIO read/write failed or returned a PRI bus fault (`0xbadfxxxx` / `0xffffffff`).
    BusError,
}

#[inline]
const fn is_bad_read(v: u32) -> bool {
    v == u32::MAX || (v & 0xfff0_0000) == 0xbad0_0000
}

/// Returns `true` when `boot42` identifies Ada Lovelace (`AD102`–`AD107`, arch `0x19`).
#[inline]
pub const fn is_ada_lovelace(boot42: u32) -> bool {
    ((boot42 >> 24) & 0x3f) == ARCH_ADA_LOVELACE
}

/// Attempts the pre-GSP Ada Lovelace SM Speed-Select unlock on `regs`.
///
/// Safe to call unconditionally during early PCI probe when `unlock_ada_tensor=1`:
/// non-Ada GPUs return `UnsupportedArch` with zero register writes, and locked GPUs
/// return `PlmLocked` with zero writes.
pub fn try_unlock_ada_tensor<R: RegisterIo>(regs: &mut R) -> AdaUnlockStatus {
    let Ok(boot42) = regs.read32(PMC_BOOT_42) else {
        return AdaUnlockStatus::BusError;
    };
    if is_bad_read(boot42) {
        return AdaUnlockStatus::BusError;
    }
    let arch = (boot42 >> 24) & 0x3f;
    if arch != ARCH_ADA_LOVELACE {
        return AdaUnlockStatus::UnsupportedArch { arch };
    }

    let Ok(plm) = regs.read32(ADA_FEAT_PLM) else {
        return AdaUnlockStatus::BusError;
    };
    if is_bad_read(plm) {
        return AdaUnlockStatus::BusError;
    }
    if (plm & PLM_WRITE_LEVEL0_ENABLE) == 0 {
        return AdaUnlockStatus::PlmLocked { plm };
    }

    let (Ok(ss0_before), Ok(ss1_before)) = (
        regs.read32(ADA_SM_SPEED_SELECT_0),
        regs.read32(ADA_SM_SPEED_SELECT_1),
    ) else {
        return AdaUnlockStatus::BusError;
    };
    if is_bad_read(ss0_before) || is_bad_read(ss1_before) {
        return AdaUnlockStatus::BusError;
    }
    if ss0_before == SS0_FULL_RATE && ss1_before == SS1_FULL_RATE {
        return AdaUnlockStatus::AlreadyUnlocked;
    }

    if regs.write32(ADA_SM_SPEED_SELECT_0, SS0_FULL_RATE).is_err()
        || regs.write32(ADA_SM_SPEED_SELECT_1, SS1_FULL_RATE).is_err()
    {
        return AdaUnlockStatus::BusError;
    }

    let (Ok(ss0_after), Ok(ss1_after)) = (
        regs.read32(ADA_SM_SPEED_SELECT_0),
        regs.read32(ADA_SM_SPEED_SELECT_1),
    ) else {
        return AdaUnlockStatus::BusError;
    };
    if ss0_after != SS0_FULL_RATE || ss1_after != SS1_FULL_RATE {
        return AdaUnlockStatus::PlmLocked { plm };
    }

    AdaUnlockStatus::Unlocked {
        ss0_before,
        ss0_after,
        ss1_before,
        ss1_after,
    }
}

#[cfg(test)]
mod tests {
    extern crate std;
    use super::*;
    use nv_rs_abi::NvStatus;
    use std::collections::BTreeMap;

    struct MockRegs {
        map: BTreeMap<u32, u32>,
        writes: usize,
    }

    impl RegisterIo for MockRegs {
        fn read32(&mut self, offset: u32) -> Result<u32, NvStatus> {
            Ok(*self.map.get(&offset).unwrap_or(&0))
        }
        fn write32(&mut self, offset: u32, value: u32) -> Result<(), NvStatus> {
            self.writes += 1;
            self.map.insert(offset, value);
            Ok(())
        }
    }

    #[test]
    fn skips_non_ada_with_zero_writes() {
        let mut regs = MockRegs {
            map: BTreeMap::new(),
            writes: 0,
        };
        regs.map.insert(PMC_BOOT_42, 0x1400_00a1); // GV100
        assert_eq!(
            try_unlock_ada_tensor(&mut regs),
            AdaUnlockStatus::UnsupportedArch { arch: 0x14 }
        );
        assert_eq!(regs.writes, 0);
    }

    #[test]
    fn respects_plm_lock_with_zero_writes() {
        let mut regs = MockRegs {
            map: BTreeMap::new(),
            writes: 0,
        };
        regs.map.insert(PMC_BOOT_42, 0x1920_00a1); // AD102
        regs.map.insert(ADA_FEAT_PLM, 0x0000_008f); // Level-3 only (bit 4 clear)
        assert_eq!(
            try_unlock_ada_tensor(&mut regs),
            AdaUnlockStatus::PlmLocked { plm: 0x8f }
        );
        assert_eq!(regs.writes, 0);
    }

    #[test]
    fn unlocks_ad102_when_level0_writable() {
        let mut regs = MockRegs {
            map: BTreeMap::new(),
            writes: 0,
        };
        regs.map.insert(PMC_BOOT_42, 0x1920_00a1); // AD102
        regs.map.insert(ADA_FEAT_PLM, 0x0000_00ff); // Level-0 writable
        regs.map.insert(ADA_SM_SPEED_SELECT_0, 0x4444_4444);
        regs.map.insert(ADA_SM_SPEED_SELECT_1, 0x0000_0004);
        assert_eq!(
            try_unlock_ada_tensor(&mut regs),
            AdaUnlockStatus::Unlocked {
                ss0_before: 0x4444_4444,
                ss0_after: SS0_FULL_RATE,
                ss1_before: 0x0000_0004,
                ss1_after: SS1_FULL_RATE,
            }
        );
        assert_eq!(
            try_unlock_ada_tensor(&mut regs),
            AdaUnlockStatus::AlreadyUnlocked
        );
    }
}
