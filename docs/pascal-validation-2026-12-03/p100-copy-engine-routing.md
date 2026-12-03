# P100 copy-engine routing validation

Physical Tesla P100, driver commit 51270e6, NVIDIA 580.178.04 userspace. Tested module SHA-256: 0b6c20056649d81604e8609d012da1b16ad81b3a7fc01525a9d8f814db4adafe.

- cuInit and cuDeviceGet succeeded. All eight CE2 allocations and all four CE0 allocations of class 0xc0b5 returned RM status 0. Before the PTOP runlist change, CE2 allocation failed with RM status 0x40.
- A subsequent RM_CONTROL 0xa06f0103 returned 0x65. cuDevicePrimaryCtxRetain returned 999. The causal relationship is unverified. CUDA context, copy verification, and inference did not complete.
- 1177 Rust unit tests and 17 integration tests passed. 150 tests were ignored. Kernel module build and static module checks passed. The published driver source matches the tested commit.
- Hardware validation of this change covered P100. Both GPUs returned to the NVIDIA driver after the run.
