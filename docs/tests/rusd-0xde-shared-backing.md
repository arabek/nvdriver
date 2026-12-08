# rusd-0xde-shared-backing

**Source:** `src/nvidia/src/rmapi/gpu_tests.rs`
(`pr10_tests::user_shared_data_00de_shared_backing_read_only_and_poll_mask_union`, in the crate; run with
`cargo test --lib user_shared_data_00de`), plus `rusd-0xde-shared-backing.c` here, which measures the size
the test asserts against.

**Verifies:** that every `RM_USER_SHARED_DATA` (`0xde`) object is a view of one GPU-wide buffer, not a
buffer of its own:
- two `0xde` handles under the same client share one `retain_shared_pages` call, and the poll RPC carries
  the union of their masks (`0x03` then `0x0f`), as `_handlePollMaskHelper` unions the `rusdObjList`;
- the object's size is the profile's `shared_data_bytes`, not a rounded page, so a mapping of the whole
  buffer is accepted and one byte past the end is refused as `INVALID_LIMIT` (`map_range`);
- a CPU mapping of it rejects write-only (`flags & 3 == 2`, `INVALID_FLAGS`) and forces read-only on the
  default flags, which is the protection stock gives the buffer (`MEMDESC_FLAGS_USER_READ_ONLY`);
- `CMD_CLS_00DE_0001` updates the handle's mask, rolls back on an engine failure, and the sibling handle
  unions with the rolled-back mask, not the failed one;
- freeing both handles drives the union down to 0 and releases the shared backing exactly once.

The size assertion is only as good as the profile constant, so the harness in this directory measures it
from the release's own headers rather than trusting the generated value.

**How to run:**
```sh
cargo test --lib user_shared_data_00de
gcc -I tmp/ogkm-620.85.02/src/common/sdk/nvidia/inc rusd-0xde-shared-backing.c -o tmp/rusd_size_check && ./tmp/rusd_size_check
```

**Expected:** 1 test passes; the harness prints 3184 for `sizeof(NV00DE_SHARED_DATA)`.

**Measured (2026-12-08, oldbox):** `test result: ok. 1 passed; 0 failed` for the test. The harness printed
`NV00DE_SHARED_DATA 3184` (= `0xc70`, matching the profile), `INIT_PARAMS 16 POLL_PARAMS 16`, and poll bits
CLOCK 1 PERF 2 MEMORY 4 POWER 8 THERMAL 16 PCI 32 FAN 64 PROC_UTIL 128.

The offline test does not cover the kernel side: `user_shared_data_backing` is a fake engine returning a
fixed token, so the buffer itself, the `0x20800afe`/`0x20800aff` RPCs and the live poll are checked on the
card, not here — see the live measurement in [ioctl-capture.md](ioctl-capture.md).
