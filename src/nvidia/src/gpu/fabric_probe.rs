//! Fabric probe facts and the reply of `NV2080_CTRL_CMD_GET_GPU_FABRIC_PROBE_INFO` (`0x208001a3`).
//!
//! Stock keeps two per-GPU inputs here. `gpuFabricProbeSetDefaults` (`gpu.c:220`, 620.85.02) leaves
//! `fabricProbeRetryDelay` at 0 and the slowdown threshold at 1, raises the delay to
//! `GPU_FABRIC_PROBE_DEFAULT_DELAY` (5, `gpu_fabric_probe.h:35`) only when an NVSwitch is detected,
//! and then lets the `NV_REG_STR_RM_GPU_FABRIC_PROBE` key override both: bits 7:0 are the delay, bits
//! 15:8 the threshold (`nvrm_registry.h:2245-2246`). The key wins even when it sets the delay back to
//! 0, so a board with no NVSwitch is supported only when the key says so.
//!
//! `gpuFabricProbeIsSupported` (`gpu_fabric_probe.c:2250`) is then `delay != 0` and, for a physical
//! GPU, a `KernelNvlink` child. This driver runs on boards with no NVSwitch, so for it the delay is
//! the registry key alone.
//!
//! The reply's later fields (`clusterUuid`, `fabricPartitionId`, `fabricCaps`, `fabricCliques`,
//! `fabricHealthMask`, `numProbeReqs`) come from the fabric probe object, which this model has no
//! state for, so the branch that reads it cannot be reached here. When the probe is supported the
//! model answers stock's degraded branch (`subdevice_ctrl_gpu_kernel.c:3298-3304`): `state = COMPLETE`
//! with the inner `status = NOT_SUPPORTED`. On the RTX A6000 the first branch is the one that runs.
use crate::rmapi::status;
use nv_rs_abi::NvStatus;

/// `GPU_FABRIC_PROBE_DEFAULT_DELAY` (`gpu_fabric_probe.h:35`), used only when an NVSwitch is detected.
pub const DEFAULT_RETRY_DELAY: u32 = 5;

/// `NV2080_CTRL_GPU_FABRIC_PROBE_STATE_*` (`ctrl2080gpu.h:4174-4177`).
pub const STATE_UNSUPPORTED: u8 = 0;
pub const STATE_NOT_STARTED: u8 = 1;
pub const STATE_IN_PROGRESS: u8 = 2;
pub const STATE_COMPLETE: u8 = 3;

/// `NV_REG_STR_RM_GPU_FABRIC_PROBE_DELAY` (`nvrm_registry.h:2245`).
pub const fn reg_delay(value: u32) -> u32 {
    value & 0xff
}

/// `NV_REG_STR_RM_GPU_FABRIC_PROBE_SLOWDOWN_THRESHOLD` (`nvrm_registry.h:2246`).
pub const fn reg_threshold(value: u32) -> u32 {
    (value >> 8) & 0xff
}

/// The per-GPU inputs `gpuFabricProbeSetDefaults` and `gpuFabricProbeIsSupported` read.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Facts {
    /// `pGpu->fabricProbeRegKeyOverride`: the registry key, 0 when the key is absent.
    pub reg_value: u32,
    /// `GPU_IS_NVSWITCH_DETECTED(pGpu)`.
    pub nvswitch_detected: bool,
    /// `GPU_GET_KERNEL_NVLINK(pGpu) != NULL`. Known for the pre-GSP chips
    /// `nvlink::pre_gsp_kernel_nvlink_present` maps; `false` for the chips it does not, which is what
    /// the model can state without reading GSP-RM's object list.
    pub kernel_nvlink: bool,
}

impl Facts {
    pub const fn new() -> Self {
        Self {
            reg_value: 0,
            nvswitch_detected: false,
            kernel_nvlink: false,
        }
    }

    /// `pGpu->fabricProbeRetryDelay` in `gpu.c:256-282`'s order: the NVSwitch default first, then the
    /// registry key, which can set it back to 0.
    pub const fn retry_delay(&self) -> u32 {
        if self.reg_value != 0 {
            reg_delay(self.reg_value)
        } else if self.nvswitch_detected {
            DEFAULT_RETRY_DELAY
        } else {
            0
        }
    }

    /// `gpuFabricProbeIsSupported` (`gpu_fabric_probe.c:2250`).
    pub const fn is_supported(&self, is_virtual: bool) -> bool {
        self.retry_delay() != 0 && (is_virtual || self.kernel_nvlink)
    }
}

fn put32(out: &mut [u8], offset: usize, value: u32) {
    out[offset..offset + 4].copy_from_slice(&value.to_le_bytes());
}

fn zero(out: &mut [u8]) {
    for byte in out.iter_mut() {
        *byte = core::hint::black_box(0);
    }
}

/// `subdeviceCtrlCmdGetGpuFabricProbeInfo_IMPL` (`subdevice_ctrl_gpu_kernel.c:3268`) for the branches
/// this model can reach. `state` is at +0 and `status` at +4, the same offsets in the 580 (56 B) and
/// the 620 (320 B) blocks, so the body does not depend on which table the caller used.
pub fn probe_info(facts: &Facts, is_virtual: bool, params: &mut [u8]) -> NvStatus {
    if params.len() < 8 {
        return status::INVALID_ARGUMENT;
    }
    zero(params);
    if !facts.is_supported(is_virtual) {
        params[0] = STATE_UNSUPPORTED;
        return status::OK;
    }
    params[0] = STATE_COMPLETE;
    put32(params, 4, status::NOT_SUPPORTED.0);
    status::OK
}

#[cfg(test)]
#[path = "fabric_probe_tests.rs"]
mod tests;
