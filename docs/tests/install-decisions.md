# install-decisions

**Source:** `tests/offline/test_install_base_version_and_pinned_modules.py` (committed; runs the real `./install.sh`).

**Verifies:** seven installer decisions, with no host devices, services or firmware touched —
which base NVIDIA release it recognizes (`NV_BASE_VERSION`, then the loaded stock module, then the
`/usr/src/nvidia*` tree, then the `580.178.04` reference, and not `nvidia_rs`'s own version read
through the `/sys/module/nvidia` link it publishes), which driver profile it selects for that base
(compiled-in profile for the detected release, `auto` never, an explicit `ga10x_gsp_rm` kept), that
a `620.x` kernel object is named and skipped rather than fed to the 580 descriptor tool, that it
refuses to install over a module it cannot remove and names that module, that a bridge is
skipped while stock `nvidia` is resident (a `/sys/module/nvidia` that is `nvidia_rs`'s own link is
not stock) instead of attempted and ignored, that the udev rules are reloaded and the existing nodes
re-triggered, and that a kernel without `CONFIG_MODULE_SRCVERSION_ALL` is reported as not comparable
rather than aborting, and that `tools/bind_dev_nodes.sh` decides the same way for the device nodes it
binds: `nvidia`, `nvidia_uvm`, `nvidia_drm` and `nvidia_modeset` count as resident only when
`/sys/module/<name>` is a real directory, so the module's own links are not read as a stock driver
(`DevNodeBindGuard`; a passing guard shows up as the next check's message because the sandbox has an
empty `/dev`).

**Only shell decisions.** The fakes do not establish that a module actually loads, that a GPU can
be claimed, or that a symbol is genuinely duplicated on a real kernel.

**Run:** `python3 tests/offline/test_install_base_version_and_pinned_modules.py`
(also step `install_decisions` in `tools/validate_all.sh`). Needs bubblewrap and unprivileged user
namespaces; skips itself without them.

**Expected:** 21 tests pass.

**Measured (2026-12-07, oldbox, bubblewrap 0.13.0):** `Ran 21 tests in 0.467s ... OK`.

**Gotcha found while writing it:** a `sudo` fake that returns without draining stdin gives the
heredoc writer SIGPIPE, which `pipefail` turns into exit 141 — the fake must `cat > /dev/null` for
`sudo tee`. A `shopt -s nullglob` left on also makes a later `ls <glob>` list the working
directory instead of reporting no match.
