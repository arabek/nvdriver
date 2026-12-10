# bind-cap-node-modes

**Source:** `tests/offline/test_dev_loop_and_fw_extractor.py`
(`TestBindDevNodesArguments.test_cap_nodes_take_the_mode_each_capability_entry_reports`; committed;
also step `test_dev_loop_scripts` in `tools/validate_all.sh`). Runs the real
`tools/bind_dev_nodes.sh` against a fake `/dev`, `/sys`, `/proc` tree with `mknod`, `chmod`, `rm`,
`mkdir` stubbed, so no host device is touched. `awk` and `stat` stay the real commands the loop needs.

**Verifies:** that the script takes the minor, the mode and the management flag from each capability
entry it publishes (`DeviceFileMinor` / `DeviceFileMode` / `DeviceFileModify` in
`/proc/driver/nvidia/capabilities/...`) instead of making every cap node 0444: `mig/config` 256 →
`nvidia-cap1` at 0400, `mig/monitor` 292 → `nvidia-cap2` at 0444, and an entry that reports
`DeviceFileModify: 0` (`fabric-imex-mgmt` here) gets no node at all, because that flag is the per-device
override of the `ModifyDeviceFiles` option (`nv-reg.h` "Option: ModifyDeviceFiles"). The mode is what decides who may open the
node, and the SMC session classes grant on the descriptor alone (`nv_cap_validate_file`), so a blanket
0444 hands the config capability to any caller. Also that `mknod` is called with the mode in octal
(`mknod` reads `-m` as octal, confirmed on this host: a node made with `-m 666` reports mode 666, not
232), that an existing node with the wrong mode is `chmod`'d rather than recreated, and that `--unbind`
walks the `nvidia-cap*` glob instead of a fixed list.

The `[ -c ]` tests cannot be satisfied in a fake tree (no char device without root), so the bind path
is entered through a symlink to a real char device and the unbind loop body is not observed — only its
glob is checked.

**Run:** `python3 tests/offline/test_dev_loop_and_fw_extractor.py`

**Expected:** 10 tests pass, 1 skipped (the GV100 extractor case needs the 580.178.04 kernel object).

**Measured (2026-12-08, oldbox):** `Ran 10 tests in 0.109s ... OK (skipped=1)`. The recorded calls were
`mknod -m 400 <root>/dev/nvidia-caps/nvidia-cap1 c 241 1`, `mknod -m 444 ... cap2 c 241 2`,
`mknod -m 400 ... cap4323 c 241 4323`.

**Measured again (2026-12-09, after the flag was honored):** `Ran 10 tests in 0.111s ... OK (skipped=1)`;
the calls are `mknod -m 400 ... cap1 c 241 1` and `mknod -m 444 ... cap2 c 241 2`, and `nvidia-cap4323`
never appears (its entry reports `DeviceFileModify: 0`).
