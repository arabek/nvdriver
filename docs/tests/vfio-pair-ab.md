# vfio-pair-ab

**Source:** `tools/vm/run_vfio_pair.py` (committed). Offline checks: `python3 tools/vm/run_vfio_pair.py --self-check`.

**Verifies:** that the same workloads run against the stock driver and `nvidia_rs` in two disposable
QEMU/KVM guests with the A6000 passed through, and that each workload's capture is diffed against the
golden with the per-golden baseline, so a known gap is not counted as new. Each step prints
`NV_RS_VFIO_STEP <name> rc=<rc> records=<n>`, so a failing workload is attributed to that workload.
The capture file is removed before each workload because the shim opens its output with `fopen(..., "a")`:
a capture left by an earlier run would be appended to and `records=` would no longer describe this run.

**Run:** `python3 tools/vm/run_vfio_pair.py --arms stock,ours --modparams ga10x_gsp_rm=620` (guest runs;
the archive must be unpackable by the running kernel and both arms' modules must be built against it — see
`docs/VFIO_GUEST_PARITY.md`).

**Expected:** `--self-check` prints `PASS` (its `checks` counts the five numbered groups, 14 assertions); a real run reports per-workload diffs.

**Measured (2026-12-09, oldbox, kernel 7.3.7-gentoo build #4, guest with `0000:0e:00.0` passed through):**

`--self-check` → `{"self_check":"PASS","checks":6}`.

Stock arm (same driver as the golden, so any difference is the guest's environment):

```
nvidia-smi-L: stock 41 steps, ours 41, divergences 0 (new 0, fixed 0)
nvidia-smi: stock 106 steps, ours 106, divergences 0 (new 0, fixed 0)
cuda-basic: stock 562 steps, ours 562, divergences 0 (new 0, fixed 0)
probe-smi-q: stock 180 steps, ours 180, divergences 2 (new 1, fixed 0)
  NEW probe-smi-q: missing in ours: control cmd=0x20801802 status=0
```

`ours` arm (`nvidia_rs` with `ga10x_gsp_rm=620`):

```
nvidia-smi-L: stock 41 steps, ours 39, divergences 2 (new 2, fixed 0)
  NEW nvidia-smi-L: missing in ours: alloc class=0xc639 status=0
  NEW nvidia-smi-L: missing in ours: alloc class=0xc640 status=0
nvidia-smi: stock 106 steps, ours 104, divergences 2 (new 2, fixed 0)
  NEW nvidia-smi: missing in ours: alloc class=0xc639 status=0
  NEW nvidia-smi: missing in ours: alloc class=0xc640 status=0
cuda-basic: stock 562 steps, ours 562, divergences 2 (new 2, fixed 0)
  NEW cuda-basic: extra in ours: control cmd=0x2080200a status=0
  NEW cuda-basic: missing in ours: control cmd=0x2080200a status=0
probe-smi-q: stock 180 steps, ours 178, divergences 4 (new 3, fixed 0)
  NEW probe-smi-q: missing in ours: alloc class=0xc639 status=0
  NEW probe-smi-q: missing in ours: alloc class=0xc640 status=0
  NEW probe-smi-q: missing in ours: control cmd=0x20801802 status=0
```

**Measured (2026-12-09 2026-12-09 18:00, oldbox, kernel build #6, `nvidia_rs.ko` rebuilt against it, `--modparams ga10x_gsp_rm=620`):**

Same stock-arm result as build #4. `ours` arm:

```
nvidia-smi-L: stock 41 steps, ours 39, divergences 2 (new 2, fixed 0)
  NEW nvidia-smi-L: missing in ours: alloc class=0xc639 status=0
  NEW nvidia-smi-L: missing in ours: alloc class=0xc640 status=0
nvidia-smi: stock 106 steps, ours 104, divergences 2 (new 2, fixed 0)
  NEW nvidia-smi: missing in ours: alloc class=0xc639 status=0
  NEW nvidia-smi: missing in ours: alloc class=0xc640 status=0
cuda-basic: stock 562 steps, ours 562, divergences 0 (new 0, fixed 0)
probe-smi-q: stock 180 steps, ours 178, divergences 4 (new 3, fixed 0)
  NEW probe-smi-q: missing in ours: alloc class=0xc639 status=0
  NEW probe-smi-q: missing in ours: alloc class=0xc640 status=0
  NEW probe-smi-q: missing in ours: control cmd=0x20801802 status=0
```

The `PERF_BOOST` ordering difference did not reproduce on this run. Without `--modparams` the `ours` arm
does not reach the workloads at all: the module asks for `nvidia/580.178.04/gsp_ga10x.bin` (only
`nvidia/620.85.02/` is installed), the first open fails with `boot failed fffffffffffffffe`, and each
workload records 15 records instead of 39/104/562/178.

**Reading the two new classes of divergence:**

- `BUS_GET_INFO` (`0x20801802`): the golden has 4 calls, both guest arms have 3, so this is the guest's
  PCIe topology, not the driver — the same stock driver in the same guest answers 3. The entry indices are
  not visible to the shim (the params block holds only `count`, `pad` and a pointer), so the missing call
  cannot be attributed to an index.
- `alloc class=0xc639`/`0xc640` (`AMPERE_SMC_CONFIG_SESSION`, `AMPERE_SMC_MONITOR_SESSION`): userspace asks
  for these only when it can open the capability descriptor. Measured in the guest after the first open of
  `/dev/nvidiactl`: the stock driver creates `/dev/nvidia-caps/nvidia-cap1` (mode 0400) and
  `/dev/nvidia-caps/nvidia-cap2` (0444); `nvidia_rs` creates no `nvidia-caps` node at all, so userspace's
  `openat` fails and it never requests the sessions. The capability check itself is implemented
  (`src/nvidia/src/rmapi/gpu.rs:8880`, `CAP_SYS_SMC_CONFIG`/`CAP_SYS_SMC_MONITOR`) and answers NV_OK for an
  administrator when the framework is absent (`src/nvidia/src/rmapi/gpu_tests.rs:17255`), so this is the
  missing Linux-facing device node, not the permission logic.
  Corrected by the 2026-12-10 run: userspace skipped the node because the model's entry reported
  `DeviceFileModify: 0`; with the flag reported from the param, userspace makes the nodes itself and the
  two sessions appear.
- `PERF_BOOST` (`0x2080200a`) in `cuda-basic`: the same control at the same count, at a different position
  (golden 434, ours 423) — an ordering difference, not a missing or extra call. It did not reproduce on the
  build #6 run, so it is not attributed to the model's ordering decision; no stock capture of the ordering
  decision was read.

**Not established:** that the `PERF_BOOST` ordering difference is the model's intended order — no stock
capture of the ordering decision was read for this run. The capability-framework question is closed: the
nodes are made by userspace from what the driver reports per entry, and the model reports the same flag
(see `docs/tests/caps-node-and-device-file-modify.md`).

## Measured again (2026-12-10 17:05, build #8, loader mode, both arms)

```
stock arm: nvidia-smi-L 41 (0), nvidia-smi 106 (0), cuda-basic 562 (0), probe-smi-q 180 (2, new 1)
ours arm:  nvidia-smi-L 41 (0), nvidia-smi 106 (0), cuda-basic 562 (0), probe-smi-q 180 (2, new 1)
  NEW probe-smi-q: missing in ours: control cmd=0x20801802 status=0
```

Same as the 2026-12-10 01:31 run: the four workloads record the golden's counts in both arms, and the only
divergence is the guest-topology `BUS_GET_INFO` one, which the stock arm also shows against the golden.

On this machine the pair runner has to be run with `sudo -n`: it calls `run_vfio_guest.py` as the user, and
the staged guest root (`target/vm-vfio/0000_0e_00_0-<arm>/root`) is root-owned from the earlier sudo runs,
so `build_initramfs` fails at `shutil.rmtree` with `PermissionError` and the runner reports
`guest runner returned no JSON` for both arms. The vfio path itself needs sudo for `/dev/vfio/34` anyway
(see `docs/VFIO_GUEST_PARITY.md`).

## Boot modes (2026-12-09, kernel build #8, `--modparams ga10x_gsp_rm=620`)

The same four workloads through QEMU's direct loader and through OVMF gave the same counts, so the boot
mode does not change the result once the card's 64-bit BARs can be placed:

| workload | loader stock / ours | EFI stock / ours |
|---|---|---|
| nvidia-smi-L | 41 / 39 | 41 / 39 |
| nvidia-smi | 106 / 104 | 106 / 104 |
| cuda-basic | 562 / 562 | 562 / 562 |
| probe-smi-q | 180 / 178 | 180 / 178 |

The EFI path needs a 64-bit PCI window that can hold BAR1 (64 GiB) and BAR3 (32 MiB) with BAR1 on its own
alignment boundary. With QEMU's default 64G the window came out 4 GiB and neither BAR could be assigned,
and each arm failed in its own way: the stock arm's probe refused the card (`NVRM: BAR1 is 0M @ 0x0`, then
`insmod /kmods/nvidia.ko: No such device`), while the model insmod'ed but its GSP-RM boot was not confirmed
(`gmc: GSP-RM boot on this GPU failed or was not confirmed stopped in this module load`), so every workload
failed (`No devices found`, `cuInit: 100`). The runner now raises the window for EFI runs
(`required_efi_hole64_gb` = BAR sum + largest BAR + slack = 129 GiB here) and both arms then ran with the
counts above. `run_vfio_guest.py` records `hole64_gb` in its report.

**Measured again (2026-12-09 23:29, build #8, loader mode, after the machine recovered):** the same counts as
the table above and the same new divergences — `alloc class=0xc639` and `0xc640` in `nvidia-smi-L`, `nvidia-smi`
and `probe-smi-q`, `control cmd=0x20801802` in `probe-smi-q`. `cuda-basic` is clean on this run (0 divergences),
so the `PERF_BOOST` ordering difference still does not reproduce. Both arms report `rmmod_ok` and
`clean_unload` true; the result is in `reports/vfio-pair.json`.

**Measured again (2026-12-10 01:31, build #8, loader mode, after the model reported `DeviceFileModify` from
the `modify_device_files` param and the model arm's `/dev/nvidia*` nodes came from the model itself):**

```
stock arm: nvidia-smi-L 41 (0), nvidia-smi 106 (0), cuda-basic 562 (0), probe-smi-q 180 (2, new 1)
ours arm:  nvidia-smi-L 41 (0), nvidia-smi 106 (0), cuda-basic 562 (0), probe-smi-q 180 (2, new 1)
  NEW probe-smi-q: missing in ours: control cmd=0x20801802 status=0
```

The `alloc class=0xc639`/`0xc640` divergences are gone: every workload now records the same number of steps
as the golden, in both arms. The only remaining divergence is the guest-topology `BUS_GET_INFO` one, which
the stock arm also shows against the golden. Both arms report `rmmod_ok` and `clean_unload` true.

The model arm ran with `compat_chardev_major=1` and no bind mount on `/dev/nvidiactl` or `/dev/nvidia<N>`.
Before that, the same run failed at NVML init (`Failed to initialize NVML: Generic operating system error`,
rc=17, no records at all): NVML's device-file management compares each `/dev/nvidia*` node against stock
major 195, and `unlink` of a bind-mounted path fails with `EBUSY`, so NVML never reached an ioctl. See
`docs/tests/caps-node-and-device-file-modify.md`.

**Re-run 2026-12-10 after the FB heap rule change (build #8, loader mode):** both arms `41 / 106 / 562 / 180`, 0 divergences on the
first three workloads, and the same single `NEW probe-smi-q: missing in ours: control cmd=0x20801802` on
both arms — the guest-topology item, unchanged. The FB entries are not compared by the gate (statuses
only), so the heap change shows up in the dumper, not in the pair: see
[fb-info-entries.md](fb-info-entries.md).

## Re-run 2026-12-10 on a quiet tree, after the device-alloc reorder

```
stock arm: nvidia-smi-L 41 (0), nvidia-smi 106 (0), cuda-basic 562 (0), probe-smi-q 180 (2, new 1)
ours arm:  nvidia-smi-L 41 (0), nvidia-smi 106 (0), cuda-basic 562 (0), probe-smi-q 180 (2, new 1)
  NEW probe-smi-q: missing in ours: control cmd=0x20801802 status=0
```

Same as the earlier build #8 run: no change from the reorder, and the only divergence is still the
guest-topology `BUS_GET_INFO` one. Both arms report `rmmod_ok` and `clean_unload` true.