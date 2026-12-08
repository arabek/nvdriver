# Fabric probe (`0x208001a3`)

`src/nvidia/src/gpu/fabric_probe.rs` models the per-GPU inputs stock keeps for the fabric probe and
the reply of `NV2080_CTRL_CMD_GET_GPU_FABRIC_PROBE_INFO` on a subdevice.

## What is modelled

- `pGpu->fabricProbeRetryDelay` as `gpu.c:220` (620.85.02) sets it: 0 by default, 5
  (`GPU_FABRIC_PROBE_DEFAULT_DELAY`, `gpu_fabric_probe.h:35`) only when an NVSwitch is detected, then
  the `NV_REG_STR_RM_GPU_FABRIC_PROBE` key over both — bits 7:0 delay, bits 15:8 threshold
  (`nvrm_registry.h:2245-2246`). The key wins even when it sets the delay back to 0, so a board with no
  NVSwitch is supported only when the key says so.
- `gpuFabricProbeIsSupported` (`gpu_fabric_probe.c:2250`): the delay first, then — for a physical GPU —
  the `KernelNvlink` child. Virtual GPUs need no child.
- The reply's two fields the model can write: `state` at +0 and `status` at +4.

## Invariants and limits

- The block size differs between the tables: 56 B in 580.178.04, 320 B in 620.85.02. The body writes
  only +0 and +4, so it is the one control the equal-size rule of `abi::native_body_applies` does not
  limit (`abi::layout_independent_body`); it answers the same way at either size.
- `clusterUuid`, `fabricPartitionId`, `fabricCaps`, `fabricCliques`, `fabricHealthMask` and
  `numProbeReqs` come from the fabric probe object, which this model has no state for. When the probe is
  supported the model answers stock's degraded branch (`subdevice_ctrl_gpu_kernel.c:3298-3304):
  `state = COMPLETE` with the inner `status = NOT_SUPPORTED`. It is not the in-progress branch, and the
  health-mask bits are not modelled.
- This driver runs on boards with no NVSwitch, so the delay is the registry key alone. On the RTX A6000
  there is no key, so the first branch is the one that runs: `state = UNSUPPORTED`, block zero, status OK.

## Decision

Answering `NOT_SUPPORTED` for this control was wrong: stock returns `NV_OK` with `state = UNSUPPORTED`
for a GPU whose probe is not supported, and NVML prints the fabric fields as `N/A` from the state, not
from an error. The control was already answered `OK` at 580's size; the 620 size was refused by the size
guard, which is why the A6000 got `NOT_SUPPORTED`.

Test record: [docs/tests/fabric-probe-control.md](tests/fabric-probe-control.md).
