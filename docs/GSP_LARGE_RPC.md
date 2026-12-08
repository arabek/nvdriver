# GSP-RM RPC records bigger than one element

Read this before changing `pass_through_gmc`'s size guard, before adding a control whose block is bigger
than one queue record, or before answering a diverging status for such a control.

Stock sends a `GSP_RM_CONTROL` block bigger than one record as several queue records
(`_issueRpcLarge`, `rpc.c:2528`); the model now does the same (`Ga10xGsp::rpc_gmc_large`). The sizes are
`ga10x_gsp::large_message(total, max_rpc_size)`, where `total` counts the RPC header (32 B), the control
header (`RM_CONTROL_HEADER_BYTES` = 40 B) and the block.

Invariants and edge cases:
- The first record is `min(total, max_rpc_size)` bytes with the RPC header counted, so its data is the
  control header plus `max_rpc_size - 32 - 40 = 65440` block bytes; each continuation record carries at
  most `max_rpc_size - 32 = 65480` bytes. A record of exactly `max_rpc_size` is the largest the queue takes
  (`ELEMENT_HDR_BYTES + size <= ELEMENT_SIZE_MAX` is equality at 65536).
- A continuation record's RPC header is zeroed but for version, signature, length and function
  (`CONTINUATION_RECORD` 71); `rpc_result` stays 0, unlike `RpcHeader::request`, which sets the sentinel.
  Sequences continue from the first record's, and the reply uses the same sequences in the same order.
- Stock's reassembly failure branch is kept: when continuation records were sent and the first reply record
  is the header alone with `rpc_result = NO_MEMORY`, the request ends as `NO_MEMORY` (`0x51`), not as the
  control status. A record whose declared length is past the record, or past `max_rpc_size`, is refused as a
  malformed reply.
- The block is streamed from the caller's buffer, not copied into a `total`-byte buffer as stock's
  `portMemAllocNonPaged` does: the model has no buffer that big (`GSP_SCRATCH_BYTES` is 8 KiB), and the
  bytes put on the queue are the same.
- The reply is reassembled into the caller's block only. The control status comes from the first reply
  record's control header (+12); the transport result is the last record read, as stock checks
  `pVgpuRpcHeader->rpc_result` after its receive loop.

The size guard in `gsp_route::pass_through_gmc` used to answer `NOT_SUPPORTED` for a block over 65440 B,
which is stock's threshold for the split (`message_buffer_remaining < paramsSize`). It is now the branch to
the split path. Measured on the A6000: `0x2080a0a4` (`PERF_VPSTATES_GET_INFO`, 67396 B, two records) answers
`0x0` with the same bytes stock gets — see [tests/gsp-large-rpc.md](tests/gsp-large-rpc.md) and
[tests/ioctl-capture.md](tests/ioctl-capture.md).
