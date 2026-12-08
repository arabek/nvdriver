# FB_GET_INFO_V2 entry list (`0x20801303`)

**Source:** [`fb-info-entries.c`](fb-info-entries.c) — the entry-list dumper. The replay gate compares
control status only, so an extra or shorter query is invisible there; this dumper shows the indices the
client asked for, which the capture shim cannot (its probe record holds only the NVOS54 top struct).

**Verifies:** which `FB_GET_INFO_V2` queries `nvidia-smi -q`'s memory sections issue, so that an extra
step can be attributed to a specific NVML function.

**How to run:**
```sh
gcc -shared -fPIC -O1 -o tmp/dump_fb_entries.so docs/tests/fb-info-entries.c -ldl
LD_PRELOAD=$(pwd)/tmp/dump_fb_entries.so timeout 60 nvidia-smi -q
```

**Measured (2026-12-08, oldbox, RTX A6000, ours loaded):** three queries, all status 0.

```text
count 3: 0x16 HEAP_FREE 0x2c1d400, 0x8 0x2cfd000, 0x9 0x2c7bac0   -> memory usage section
count 2: 0x5 BAR1_SIZE 0x4000000, 0x1d BAR1_AVAIL_SIZE 0x3fffe00  -> BAR1 usage section
count 2: 0x34 PROTECTED_MEM_SIZE_FREE_KB 0x0, 0x33 TOTAL 0x0      -> Conf Compute section
```

Values are in KiB, so BAR1 total is 64 GiB, as `lspci` shows for region 1. Stock's capture of the same
probe has two queries, so one of these three is ours' extra step. NVML is the same binary on both sides and
its query sites use fixed entry sets (libnvidia-ml 620.85.02: `FUN_00235340` asks `{0x16, 0x8, 0x9}`,
`FUN_002351f0` asks `{0x5, 0x1d}`, `FUN_00236e80` asks `{0x34, 0x33}`), and stock's two query pins are
`{0x16, 0x8, 0x9}` and `{0x34, 0x33}`, so the extra step is ours' **BAR1** query, not the Conf Compute one.

`nvmlDeviceGetBAR1MemoryInfo` reaches `FUN_002351f0` only when `FUN_001a7450()` is false; that guard is
`FUN_001a6e00(&DAT_0177dc80) == 1`, a global NVML state, and when it is true NVML returns
`NVML_ERROR_NOT_SUPPORTED` (3) without any ioctl. Stock printed the BAR1 section with values, so its state
was not 1, yet no query was issued, so stock answered that section from a cached read. The state is on
NVML's side and the capture cannot show which input set it, so this is not closed: closing it needs a
capture that records the payloads NVML reads, on both sides, which needs the stock modules loaded again.