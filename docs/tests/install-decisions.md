# install-decisions

**Source:** `tests/offline/test_install_base_version_and_pinned_modules.py` (committed; runs the real `./install.sh`).

**Verifies:** four installer decisions, with no host devices, services or firmware touched —
which base NVIDIA release it recognizes (loaded stock module, then `/usr/src/nvidia*` tree, then
the `580.178.04` reference, then `NV_BASE_VERSION`), which driver profile it selects for that base
(compiled-in profile for the detected release, `auto` never, an explicit `ga10x_gsp_rm` kept), that
a `620.x` kernel object is named and skipped rather than fed to the 580 descriptor tool, that it
refuses to install over a module it cannot remove and names that module, that a bridge is
skipped while stock `nvidia` is resident instead of attempted and ignored, and that a kernel
without `CONFIG_MODULE_SRCVERSION_ALL` is reported as not comparable rather than aborting.

**Only shell decisions.** The fakes do not establish that a module actually loads, that a GPU can
be claimed, or that a symbol is genuinely duplicated on a real kernel.

**Run:** `python3 tests/offline/test_install_base_version_and_pinned_modules.py`
(also step `install_decisions` in `tools/validate_all.sh`). Needs bubblewrap and unprivileged user
namespaces; skips itself without them.

**Expected:** 16 tests pass.

**Measured (2026-12-07, oldbox, bubblewrap 0.13.0):** `Ran 16 tests in 0.380s ... OK`.

**Gotcha found while writing it:** a `sudo` fake that returns without draining stdin gives the
heredoc writer SIGPIPE, which `pipefail` turns into exit 141 — the fake must `cat > /dev/null` for
`sudo tee`. A `shopt -s nullglob` left on also makes a later `ls <glob>` list the working
directory instead of reporting no match.
