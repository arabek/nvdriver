# Standalone Pascal 0xd01 retest

An independent PCIe P100 retest in [issue #141](https://github.com/QuixiAI/nvdriver/issues/141#issuecomment-7369190778) reported cuInit=0 and cuDevicePrimaryCtxRetain=801 on all five P100s at e15765d. The first failing RM control was 0xd01, with status 0x56. Our physical P100 trace with the cumulative fork showed RM 0 and framebuffer address-space type 2 for the same channel control. Its context still stalls after the subsequent GPFIFO schedules.

The [standalone patch](pascal-d01-upstream-9d327bf.patch) applies to upstream 9d327bf57c698d16312d3070e8e5cf58c618902b. It contains only the channel USERD address-space response and its test from 9f44383. Application reproduces tree 4c1ee8f5dd47aeefee459fdfb4a0ff8871bd6754. The targeted regression, module build and static module gate passed. Module SHA-256: 659d5aba40cd6889b8eda8a4c3abc901f2d0cda5adb3ade0667931263333eaa9.

The standalone build was subsequently tested on one physical PCIe Tesla P100 with NVIDIA 580.178.04 userspace. cuInit and cuDeviceGet succeeded. The framebuffer-backed channel query 0xd01 returned RM status 0 and FBMEM type 2 (trace sequence 125). The next request, RM_MAP_MEMORY 0x4e for 512 bytes of channel USERD, returned RM status 0x56 (sequence 126). cuDevicePrimaryCtxRetain returned 801. Both cards returned to the NVIDIA driver.

This isolates the address-space fix and identifies a separate USERD mapping failure. Other fixes from the cumulative fork are outside this patch.
