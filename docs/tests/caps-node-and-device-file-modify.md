# caps-node-and-device-file-modify

**Source:** `kernel-open/nvidia/rmapi_node.c` (`modify_device_files` param, `nv_rs_proc_params_show`,
`nv_rs_proc_cap_show`, the two `device_create` sites), `tools/vm/run_vfio_guest.py` (model arm: no
`/proc/driver` overlay, `compat_chardev_major=1`, no bind mount on `/dev/nvidiactl` or `/dev/nvidia<N>`),
`tools/bind_dev_nodes.sh` (per-entry flag), guest run through `tools/vm/run_vfio_guest.py`.

**Verifies:** the rule stock's capability driver states — `cap->modify = NVreg_ModifyDeviceFiles`
(`nv-caps.c:719`), reported per entry as `DeviceFileModify` (`nv-caps.c:428`), with the documented default
1 (`nv-reg.h:89-108`) — and what userspace does with it: NVML reads the entry, and only when the entry
reports 1 does it manage the node (`mkdir` `/dev/nvidia-caps`, `mknodat` each entry with the entry's own
mode), then opens it and requests the SMC session. The model's own capability check was already right;
the reported flag was the gap.

The second half is the node identity: NVML compares each `/dev/nvidia*` node against stock major 195
(`NV_RS_NV_MAJOR`), so the node must be the model's own major-195 device, not a bind-mounted misc device.

**Run:** `python3 tools/vm/run_vfio_guest.py --bdf 0000:0e:00.0 --driver rust --modparams 'ga10x_gsp_rm=620 compat_chardev_major=1' --no-unload --cmd '...'`
with the guest command reading the proc entries, listing `/dev/nvidia*`, and running `nvidia-smi -L`
under the capture shim. Offline: `python3 tests/offline/test_dev_loop_and_fw_extractor.py`.

**Measured (2026-12-09, oldbox, kernel build #8, guest with the A6000 passed through):**

Stock guest, `cat /proc/driver/nvidia/capabilities/mig/{config,monitor}`:
`1 / 256 / 1` and `2 / 292 / 1`. Before the change the model printed `DeviceFileModify: 0` for both.

Before the harness change, the model guest failed `nvidia-smi -L` with `Failed to initialize NVML:
Generic operating system error`. The strace shows the reason: NVML read the entry, found the node's
device number was not `195:*` (the harness bind-mounted the model's misc device, `10:265`), decided the
node was invalid, and `unlink("/dev/nvidiactl")` returned `EBUSY` because the path is a mount point, so
NVML's device-file management failed and NVML init never reached an ioctl. In the stock arm the same path
succeeded because its node was `195:255`.

With `compat_chardev_major=1` the model publishes the nodes itself (`195:255`, `195:0`), NVML's check
passes without recreating anything, and `nvidia-smi -L` runs: 39 records, and the two SMC session allocs
(`class=0xc639`, `class=0xc640`) are present, which is what the pair run had counted as missing.

`tools/bind_dev_nodes.sh` now skips an entry whose `DeviceFileModify` is 0. Measured:
`Ran 10 tests in 0.111s ... OK (skipped=1)` — `mknod -m 400 .../nvidia-cap1 c 241 1` and
`mknod -m 444 .../nvidia-cap2 c 241 2` are called, `nvidia-cap4323` is not.

**Not established:** that the pair run's per-workload counts are unchanged by the harness change — the pair
run after this change is recorded in `docs/tests/vfio-pair-ab.md`.
