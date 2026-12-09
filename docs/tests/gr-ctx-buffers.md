# GR context-buffer table for one channel (`gr-ctx-buffers.py`)

Verifies that both drivers report the same per-buffer table and the same total for one graphics
channel: `NV2080_CTRL_CMD_GR_GET_CTX_BUFFER_INFO` (`0x20801219`) entry by entry, and
`NV2080_CTRL_CMD_GR_GET_CTX_BUFFER_SIZE` (`0x20801218`) as the summed VA.

## Run

```sh
sh tools/ioctl_capture/capture_stock.sh run gr-ctx-buffers -- python3 docs/tests/gr-ctx-buffers.py
```

or, to see the output directly, run the test with the capture shim only:

```sh
NV_CAPTURE_OUT=captures/gr-ctx-buffers-ours.jsonl LD_PRELOAD=captures/.build/nv_ioctl_capture.so \
  python3 docs/tests/gr-ctx-buffers.py
```

libcuda builds the client, device, subdevice, TSG and channel; a raw RM channel alloc needs a GP
FIFO mapped in the VA space, so the test lets libcuda make the channel and reads it back by handle.

## Gotchas found running it

- `0x20801219` is kernel-privileged: `rmControlValidateClientPrivilegeAccess` (`control.c:699/711`)
  requires `RS_PRIV_LEVEL_KERNEL`, and a root user process only reaches `RS_PRIV_LEVEL_USER_ROOT`, so
  both drivers answer `0x1b` (`INSUFFICIENT_PERMISSIONS`). Confirmed by running the test on both sides.
- The same table *is* readable from user space through the NON_PRIVILEGED device control
  `0x801707` (`NV0080_CTRL_CMD_FIFO_GET_ENGINE_CONTEXT_PROPERTIES`, flags `0x50148`); `0x20800a32` is
  INTERNAL (flags `0x1c1c0`) and answers `0x56` for user clients on both drivers.
- `NVOS54_PARAMETERS` needs the `pad` word between `cmd` and `pParams`:
  `Os54(hClient, hObject, cmd, 0, pParams, paramsSize, status)`. Without that pad every raw-ioctl
  control returns `0x1f`.
- Entry offsets in `NV2080_CTRL_GR_CTX_BUFFER_INFO` (80 bytes, `ctrl2080/ctrl2080gr.h:1090`): alignment 0, size 8,
  bufferHandle 16, pageCount 24, physAddr 32, bufferType 40, aperture 44, kind 48, pageSize 52,
  bIsContigous 56, bGlobalBuffer 57, bLocalBuffer 58, bDeviceDescendant 59, uuid 60. An earlier version of
  this line put `bufferExternalId` at 44 and shifted aperture/kind/pageSize by 4; the struct has no such
  field, and the measurement reads the offsets above.

## Measured

Stock 620.85.02 (GA102, RTX A6000) static table read through `0x801707`, matched entry by entry
against the model's table: engine 0 `158300/1000`, 9 `11c00/1000`, 0x10 `5000/1000`, 0x11 `3000/100`,
0x12 `20000/100`, 0x13 `851200/1000`, 0x14 `80000/100`, 0x15 `0`, 0x16 `464/1000`, 0x17 `10000/1000`,
0x18 `80000/1000`, 0x19 `0`.

| side | `0x20801218` total | status | how read |
| --- | --- | --- | --- |
| stock 620.85.02 | `0xF74000` | 0 | kernel client, `docs/tests/gr-ctx-kernel-measure.c` |
| `nvidia_rs`, before the traced rules | `0xBB6000` | 0 | user process |
| `nvidia_rs`, with the PTE-kind clause in the page rule | `0xF81000` | 0 | user process |
| `nvidia_rs`, with the traced rules | `0xF74000` | 0 | kernel client, guest route, both boot modes |

The `0xD000` in the third row is the BUNDLE CB: the PTE-kind clause rounded `0x3000` up to the 64 KB big
page. The traced rule (`_memmgrPickDefaultGpuPageSize`, `mem_mgr.c:1831`) does not consult the PTE kind for
RM's own pitch buffers, so BUNDLE keeps the 4 KB page and the model's total is `0xF74000`, which the last
row measures on the model side in both boot modes. Only a kernel client can read `0x20801219`, so the table
itself is not observable from user space on either driver — see
[gr-ctx-kernel-measure.md](gr-ctx-kernel-measure.md) for the measured stock table.

## Deliberate divergence: the BAR1 window

`nvidia_rs` maps the full BAR1 window (`bar1_mapped` = full VRAM, `kernel-open/nvidia/pci_adapter.c`
expands ReBAR by default); the stock binary driver leaves BAR1 at 256 MiB unless
`NVreg_EnableResizableBar` is set. This is recorded in `docs/PARITY_AND_UNLOCKS.md` as an unlock and is
**not** to be matched: the traced page-size rule (`_memmgrPickDefaultGpuPageSize`, `mem_mgr.c:1831`) does not
consult the window at all — it decides from size, format and whether the allocation is a client allocation —
so the model applies the same rule and keeps its full window.
