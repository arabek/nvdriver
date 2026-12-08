# PCIe link control/status indices (`BUS_GET_INFO` 7, 8, 9, 10, 0x17)

**Source:** `src/nvidia/src/gpu/cpu_rm_info_tests.rs`
(`cargo test --lib cpu_rm_info`), and the ioctl dumper
[`pcie-link-control-status.c`](pcie-link-control-status.c) for the out-of-line entry list, which the
capture shim cannot see (the params block holds only `count`, `pad` and a pointer to the entries).

**Verifies:** that the model answers the link control/status indices with the PCIe capability's `+0x10`
dword unchanged, as stock's CPU-RM does (`kbifControlGetPCIEInfo` → `kbifGetGpuLinkControlStatus`,
`clPcieReadPortConfigReg(CL_PCIE_LINK_CTRL_STATUS)`): Link Control in the low half (ASPM 1:0), Link
Status in the high half (speed 19:16, width 25:20). Those indices are not in `getBusInfos`' `bSendRpc`
list, so GSP-RM does not answer them for the CPU-RM. Before the fix the model sent the whole list to
GSP-RM and left index 7 at 0, so `nvmlDeviceGetCurrPcieLinkWidth` returned 999
(`NVML_ERROR_UNKNOWN`) and `nvidia-smi -q` printed `Unknown Error` for the current link width.

**How to run:**
```sh
cargo test --lib cpu_rm_info
gcc -shared -fPIC -O1 -o tmp/dump_bus_info.so docs/tests/pcie-link-control-status.c -ldl
LD_PRELOAD=$(pwd)/tmp/dump_bus_info.so python3 tmp/nvml_width_only.py
```

**Expected:** the test passes; the dumper prints the entry list before and after the control, and the
NVML call reports the live link width.

**Measured (2026-12-08, oldbox, RTX A6000 `0000:0e:00.0`):**

```text
cargo test --lib cpu_rm_info   -> test result: ok. 4 passed; 0 failed
```

Config space: the GPU's PCIe capability is at `0x78`, Link Control `0x140`, Link Status `0x1081`, so index 7
answers `0x10810140` (speed 1, width 8); the root port `0000:00:03.2` (capability `0x58`, Link Control `0xc40`,
Link Status `0x3081`) answers `0x30810c40` for 8 and 10.

Live with the fix loaded, from the dumper (one entry, index then data):

```text
params: 01 00 00 00 00 00 00 00 10 23 0b 56 ff 7f 00 00
list before: 07 00 00 00 00 00 00 00
status 0
list after:  07 00 00 00 40 01 82 10        -> 0x10820140, the link had trained to speed 2
```

and for the entry NVML asks first, index 0 (bus type), `03 00 00 00` = 3. `nvmlDeviceGetCurrPcieLinkWidth`
returns rc 0 value 8 and `nvidia-smi -q` prints `Current: 8x`, as stock does; before the fix the same call
returned 999 and `nvidia-smi -q` printed `Unknown Error`.

Re-read at 17:15 the link had trained back to speed 1: index 7 answers `0x10810140`,
`nvmlDeviceGetCurrPcieLinkGeneration` rc 0 value 1, matching stock's `Current: 1`. The speed and width fields
are live link state, so they can change between readings.