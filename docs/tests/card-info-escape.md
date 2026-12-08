# `NV_ESC_CARD_INFO` reply (`card-info-escape.c`)

**Source:** [`card-info-escape.c`](card-info-escape.c) — issues `NV_ESC_CARD_INFO` (200) on
`/dev/nvidiactl` and prints each valid entry by wire offset (`nv_ioctl_card_info_t`, 72 bytes:
valid at 0, `nv_pci_info_t` at 4, gpu_id 16, interrupt_line 20, reg_address 24, reg_size 32,
fb_address 40, fb_size 48, minor 56).

**Verifies:** what the loaded driver reports per GPU, since the CUDA runtime's device memory view comes
from this escape.

**How to run:**
```sh
gcc -O1 docs/tests/card-info-escape.c -o tmp/card-info-escape && ./tmp/card-info-escape
```

The request must be `_IOC(_IOC_READ | _IOC_WRITE, 'F', 200, size)`: `nv_rs_plan()` in
`kernel-open/nvidia/ioctl_policy.h` returns ENOTTY for a type other than `'F'` and EINVAL for any
other direction, so a hand-built request value fails before the escape is reached.

**Measured (2026-12-08, oldbox, RTX A6000, ours loaded):**

```text
entry 0 valid gpu_id 0xe00 pci 0:14:0:0 id 10de:2230 minor 0
  reg 0xfb000000 size 0x1000000  fb 0x5000000000 size 0x1000000000 (65536 MiB)
```

`fb_size` is the BAR1 size, not the VRAM size, and that matches stock: `nv.c` copies `nv->fb->size` into
the card info, and `nv-pci.c` prints that same field as the BAR1 size. So this escape is not the source
of the `cudaMemGetInfo` zero in [cuda-device-props.md](cuda-device-props.md).
