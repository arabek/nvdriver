# P104 graphics activity before GO_IDLE

Physical P104-100, diagnostic commit 6e87a6a, module SHA-256 0130155717bd05b4093803a05fa82bfa73b63516633290b574b1914673ffa5b7.

The diagnostic waits for GR to drain at bundle index 0x11 (address 0x1e100, data 1), before either GO_IDLE write. Both attempts reached the 2001 ms timeout without submitting the command. The last snapshots were valid (mask 0xf): GR was enabled, GR_STATUS stayed 1, GR_ACTIVITY was 0x00204001 and FIFO_ENGINE_STATUS was 0x90071007. GR_BUSY was observed throughout the wait without a sampled BUSY-and-CHSW condition. This places persistent GR activity before GO_IDLE. It does not identify which earlier command or graphics state prevents the drain. cuInit returned 100, and no context or inference was reached. Both cards returned to the NVIDIA driver.

Six MMIO fixture cases and 1123 Rust tests passed, with 167 skipped. Module build and the static gate passed. Apply the [pre-GO_IDLE patch](p104-pre-go-idle-diagnostic.patch) after the [warm graphics](p104-warm-graphics-diagnostic.patch), [fault/trap](p104-fault-trap-diagnostic.patch) and [FECS/GPCCS](p104-fecs-gpccs-diagnostic.patch) patches to PR #358 commit 38e29d9fef9b89203b972c561431a4137b97424e. The series reproduces tested tree 3b444c32da02e2d6259f6e3e6704c86b780036aa.
