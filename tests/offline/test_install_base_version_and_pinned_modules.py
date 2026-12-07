"""Run the real installer in a private namespace with no host devices, services or firmware.

Only installer decisions are tested: which base driver release it recognizes, which driver
profile it selects for that base, which loaded module it refuses to install over, and when a
bridge cannot be inserted. The fakes do not
establish that a module actually loads, that a GPU can be claimed, or that a symbol is
duplicated on a real kernel.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SRC = '7.3.7-gentoo'
CORE = 'nvidia_rs'
DRM = 'nvidia_rs_drm'
UVM_BRIDGE = 'nvidia_rs_uvm_bridge'
MODESET_BRIDGE = 'nvidia_rs_modeset_bridge'

HOOKS = r'''
uname() { [ "$1" = "-r" ] && echo "$KREL" || command uname "$@"; }
lsmod() { cat /work/modules; }
mountpoint() { return 1; }
mokutil() { echo 'SecureBoot disabled'; }
make() { printf 'make:%s\n' "$*" >> /work/events; }
python3() { printf 'python3:%s\n' "$*" >> /work/events; }
udevadm() { :; }
depmod() { printf 'depmod:%s\n' "$*" >> /work/events; }
systemctl() {
    printf 'systemctl:%s\n' "$*" >> /work/events
    [ "$1" != "is-active" ] || [ "$PERSISTENCED" = "1" ]
}
tee() {
    printf 'tee:%s\n' "$2" >> /work/events
    cat > /dev/null
}
install() { printf 'install:%s\n' "$*" >> /work/events; }
modinfo() {
    printf 'modinfo:%s\n' "$*" >> /work/events
    case "$1" in
        -F) cat /work/srcfield ;;
        -n) echo "$2" ;;
    esac
}
sudo() {
    printf 'sudo:%s\n' "$*" >> /work/events
    case "$1" in
        rmmod) [ "$FAIL_RMMOD" != "$2" ] ;;
        modprobe) [ "$FAIL_MODPROBE" != "$2" ] ;;
        # The installer pipes heredocs here; a fake that returns without draining stdin
        # gives the writer SIGPIPE, which pipefail turns into a failure.
        tee) cat > /dev/null ;;
        *) : ;;
    esac
}
'''

# Every path the installer writes to is a tmpfs in the sandbox; the fixtures below are the
# only host content it can see.
WRITABLE = ['/etc/modprobe.d', '/etc/modules-load.d', '/etc/udev/rules.d',
            '/etc/systemd/system', '/usr/local/sbin', '/lib/modules', '/lib/firmware']


def sandbox_works():
    bwrap = shutil.which('bwrap')
    if not bwrap:
        return False
    probe = subprocess.run([bwrap, '--unshare-all', '--ro-bind', '/usr', '/usr',
                            '--symlink', 'usr/bin', '/bin', '--symlink', 'usr/lib', '/lib',
                            '--symlink', 'usr/lib64', '/lib64', '/usr/bin/true'],
                           capture_output=True)
    return probe.returncode == 0


@unittest.skipUnless(sandbox_works(), 'requires bubblewrap and unprivileged user namespaces')
class InstallerDecisions(unittest.TestCase):
    def exercise(self, loaded=(), modules=(), env=None):
        """loaded: modules lsmod must report. env['profiles']: which profile files exist."""
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            for name in ('kernel-open/nvidia_rs.ko',
                         'kernel-open/nvidia_rs_drm.ko',
                         'kernel-open/nvidia_rs_modeset.ko',
                         'kernel-open/uvm_bridge/nvidia_rs_uvm_bridge.ko',
                         'kernel-open/modeset_bridge/nvidia_rs_modeset_bridge.ko'):
                (work / name).parent.mkdir(parents=True, exist_ok=True)
                (work / name).touch()
            (work / 'tools').mkdir()
            (work / 'tools/extract_gv100_firmware.py').touch()
            for release in env.get('profiles', ()):
                (work / 'src/nvidia/src/profile').mkdir(parents=True, exist_ok=True)
                (work / 'src/nvidia/src/profile' / f'v{release.replace(".", "_")}.rs').touch()
            (work / 'modules').write_text(''.join(f'{m} 4096 1\n' for m in loaded))
            (work / 'hooks.sh').write_text(HOOKS)
            (work / 'events').touch()
            (work / 'srcfield').write_text(env.get('srcfield', 'SRC') + '\n')
            sysdir = work / 'sys'
            (sysdir / 'bus/pci/drivers/nvidia_rs').mkdir(parents=True)
            for m in loaded:
                (sysdir / 'module' / m).mkdir(parents=True)
                field = env.get('srcfield', 'SRC')
                if field:
                    (sysdir / 'module' / m / 'srcversion').write_text(field + '\n')
            if env.get('link_nvidia_to_rs'):
                (sysdir / 'module/nvidia_rs/version').write_text('0.2.0\n')
                (sysdir / 'module/nvidia').symlink_to('nvidia_rs')
            if env.get('STOCK_VERSION'):
                (sysdir / 'module/nvidia').mkdir(parents=True, exist_ok=True)
                (sysdir / 'module/nvidia/version').write_text(env['STOCK_VERSION'] + '\n')
            usrsrc = work / 'usr/src'
            usrsrc.mkdir(parents=True)
            for d in env.get('usr_src', ()):
                (usrsrc / d / 'nvidia').mkdir(parents=True, exist_ok=True)
                (usrsrc / d / 'nvidia/nv-kernel.o_binary').touch()
            shutil.copyfile(ROOT / 'install.sh', work / 'install.sh')
            command = [shutil.which('bwrap'), '--unshare-all', '--die-with-parent',
                       '--cap-drop', 'ALL', '--ro-bind', '/usr', '/usr',
                       '--symlink', 'usr/bin', '/bin', '--symlink', 'usr/sbin', '/sbin',
                       '--symlink', 'usr/lib', '/lib', '--symlink', 'usr/lib64', '/lib64',
                       '--dev', '/dev', '--proc', '/proc', '--tmpfs', '/tmp',
                       *[a for d in WRITABLE for a in ('--tmpfs', d)],
                       '--bind', str(work), '/work',
                       '--ro-bind', str(sysdir), '/sys',
                       '--ro-bind', str(usrsrc), '/usr/src',
                       '--chdir', '/work', '--clearenv',
                       '--setenv', 'PATH', '/usr/bin:/bin',
                       '--setenv', 'BASH_ENV', '/work/hooks.sh',
                       '--setenv', 'KREL', SRC,
                       '--setenv', 'PERSISTENCED', '0',
                       '--setenv', 'SKIP_VOLTA_FOREVER', '1',
                       '--setenv', 'BUILD_BRIDGES', env.get('BUILD_BRIDGES', '1'),
                       '--setenv', 'FAIL_RMMOD', env.get('FAIL_RMMOD', ''),
                       '--setenv', 'FAIL_MODPROBE', env.get('FAIL_MODPROBE', ''),
                       *[a for k, v in env.items() if k not in ('STOCK_VERSION', 'usr_src', 'BUILD_BRIDGES', 'profiles', 'srcfield', 'link_nvidia_to_rs')
                        for a in ('--setenv', k, v)],
                       '/bin/bash', '/work/install.sh']
            proc = subprocess.run(command, capture_output=True, text=True, timeout=30)
            return proc.returncode, proc.stdout + proc.stderr, (work / 'events').read_text()

    def test_recognises_the_base_from_the_loaded_stock_module(self):
        rc, out, _ = self.exercise(loaded=[CORE], env={'STOCK_VERSION': '620.85.02'})
        self.assertEqual(rc, 0, out)
        self.assertIn('detected base: 620.85.02', out)

    def test_recognises_the_base_from_the_installed_tree_when_no_module_is_loaded(self):
        rc, out, _ = self.exercise(loaded=[CORE], env={'usr_src': ('nvidia-620.85.02',)})
        self.assertEqual(rc, 0, out)
        self.assertIn('detected base: 620.85.02', out)

    def test_falls_back_to_the_reference_release_when_neither_is_present(self):
        rc, out, _ = self.exercise(loaded=[CORE], env={})
        self.assertEqual(rc, 0, out)
        self.assertIn('detected base: 580.178.04', out)

    def test_an_explicit_base_overrides_both(self):
        rc, out, _ = self.exercise(loaded=[CORE], env={'STOCK_VERSION': '620.85.02',
                                                       'NV_BASE_VERSION': '580.178.04'})
        self.assertEqual(rc, 0, out)
        self.assertIn('detected base: 580.178.04', out)

    def test_a_base_outside_the_supported_set_is_named(self):
        rc, out, _ = self.exercise(loaded=[CORE], env={'NV_BASE_VERSION': '595.01.01'})
        self.assertEqual(rc, 0, out)
        self.assertIn('outside the supported set (580 620)', out)

    def test_a_620_object_is_not_fed_to_the_580_descriptor_tool(self):
        rc, out, events = self.exercise(loaded=[CORE], env={'usr_src': ('nvidia-620.85.02',)})
        self.assertEqual(rc, 0, out)
        self.assertIn('it is 620.85.02, and the descriptor list is 580.178.04 data', out)
        self.assertFalse([e for e in events.splitlines() if e.startswith('python3:')], events)

    def test_a_pinned_module_aborts_with_the_module_named(self):
        rc, out, events = self.exercise(loaded=[CORE, DRM], env={'FAIL_RMMOD': DRM})
        self.assertEqual(rc, 1)
        self.assertIn('still loaded', out)
        self.assertIn(DRM, out)
        # The installer must name the module it could not remove, not exit from a bare rmmod.
        self.assertIn(f'sudo:rmmod {DRM}', events)
        self.assertIn('fuser -v /dev/nvidia* /dev/dri/*', out)
        # Nothing is installed or loaded after the abort.
        self.assertFalse([e for e in events.splitlines() if e.startswith(('sudo:install', 'sudo:modprobe'))],
                         events)

    def test_a_removable_module_still_installs_and_loads(self):
        rc, out, events = self.exercise(loaded=[CORE, DRM], env={})
        self.assertEqual(rc, 0, out)
        self.assertIn(f'sudo:rmmod {DRM}', events)
        self.assertIn(f'sudo:modprobe {CORE}', events)
        self.assertIn('installed and verified', out)

    def test_bridges_are_skipped_while_stock_nvidia_is_resident(self):
        rc, out, events = self.exercise(loaded=[CORE], env={'STOCK_VERSION': '620.85.02'})
        self.assertEqual(rc, 0, out)
        self.assertIn('Skipping bridge load', out)
        self.assertFalse([e for e in events.splitlines()
                          if e in (f'sudo:modprobe {UVM_BRIDGE}', f'sudo:modprobe {MODESET_BRIDGE}')], events)

    def test_bridges_are_attempted_when_stock_nvidia_is_out(self):
        rc, out, events = self.exercise(loaded=[CORE], env={'usr_src': ('nvidia-620.85.02',)})
        self.assertEqual(rc, 0, out)
        self.assertIn(f'sudo:modprobe {UVM_BRIDGE}', events)
        self.assertIn(f'sudo:modprobe {MODESET_BRIDGE}', events)

    def test_a_failed_bridge_load_is_reported_not_ignored(self):
        rc, out, events = self.exercise(loaded=[CORE], env={'usr_src': ('nvidia-620.85.02',),
                                                            'FAIL_MODPROBE': UVM_BRIDGE})
        self.assertEqual(rc, 0, out)
        self.assertIn(f'WARN: {UVM_BRIDGE} did not load', out)
        self.assertIn(f'sudo:modprobe {MODESET_BRIDGE}', events)

    def test_nothing_loaded_leaves_nothing_to_verify(self):
        rc, out, _ = self.exercise(loaded=[], env={'usr_src': ('nvidia-620.85.02',)})
        self.assertEqual(rc, 1)
        self.assertIn('none of the installed modules is loaded', out)


    def test_a_compiled_in_profile_is_selected_for_the_detected_base(self):
        rc, out, events = self.exercise(loaded=[CORE], env={'STOCK_VERSION': '620.85.02',
                                                            'profiles': ('620.85.02',)})
        self.assertEqual(rc, 0, out)
        self.assertIn('driver profile: 620.85.02 (ga10x_gsp_rm=620.85.02)', out)
        self.assertIn(f'sudo:modprobe {CORE} runtime_engines=1 pci_target=* ga10x_gsp_rm=620.85.02',
                      events, events)

    def test_a_base_without_a_compiled_in_profile_keeps_the_580_path(self):
        rc, out, events = self.exercise(loaded=[CORE], env={'profiles': ('615.71.09',)})
        self.assertEqual(rc, 0, out)
        self.assertIn('none compiled in for 580.178.04', out)
        self.assertNotIn('ga10x_gsp_rm', events, events)

    def test_an_explicit_ga10x_gsp_rm_is_not_overridden(self):
        rc, out, events = self.exercise(loaded=[CORE], env={'STOCK_VERSION': '620.85.02',
                                                            'profiles': ('620.85.02',),
                                                            'MODPROBE_ARGS': 'ga10x_gsp_rm=auto'})
        self.assertEqual(rc, 0, out)
        self.assertIn('the one in MODPROBE_ARGS is kept', out)
        self.assertIn('ga10x_gsp_rm=auto', events, events)
        self.assertNotIn('ga10x_gsp_rm=620.85.02', events, events)
    def test_a_kernel_without_srcversion_says_it_cannot_compare(self):
        rc, out, events = self.exercise(loaded=[CORE, DRM], env={'srcfield': ''})
        self.assertEqual(rc, 0, out)
        self.assertIn('not compared: no srcversion', out)
        self.assertIn('2 module(s), 0 compared by srcversion', out)

    def test_the_base_is_not_read_through_nvidia_rs_own_sysfs_link(self):
        rc, out, events = self.exercise(loaded=[CORE], env={'link_nvidia_to_rs': True})
        self.assertEqual(rc, 0, out)
        self.assertIn('detected base: 580.178.04', out)

    def test_udev_rules_are_reloaded_and_existing_nodes_re_triggered(self):
        rc, out, events = self.exercise(loaded=[CORE], env={'usr_src': ('nvidia-620.85.02',)})
        self.assertEqual(rc, 0, out)
        self.assertIn('sudo:udevadm control --reload-rules', events, events)
        self.assertIn('sudo:udevadm trigger --subsystem-match=misc --subsystem-match=drm', events, events)

    def test_the_bridge_check_does_not_read_nvidia_rs_own_sysfs_link(self):
        # /sys/module/nvidia is a link to nvidia_rs, so the stock driver is not resident and the
        # bridges can be inserted; reading the link would have reported stock nvidia as resident.
        rc, out, events = self.exercise(loaded=[CORE], env={'link_nvidia_to_rs': True})
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Skipping bridge load', out)
        self.assertIn(f'sudo:modprobe {UVM_BRIDGE}', events, events)
        self.assertIn(f'sudo:modprobe {MODESET_BRIDGE}', events, events)
        self.assertNotIn('stock nvidia is still loaded', out)
@unittest.skipUnless(sandbox_works(), 'requires bubblewrap and unprivileged user namespaces')
class DevNodeBindGuard(unittest.TestCase):
    """The bind step decides from /sys/module whether a stock module is resident. nvidia_rs
    publishes its own links there, so a link must not read as a stock module. The sandbox has an
    empty /dev, so a passing guard is seen as the next check's message, not as a bind."""

    def decide(self, names):
        with tempfile.TemporaryDirectory() as td:
            sysdir = Path(td) / 'sys'
            (sysdir / 'module/nvidia_rs').mkdir(parents=True)
            for name in names:
                if name in ('nvidia', 'nvidia_uvm'):
                    (sysdir / 'module' / name).symlink_to('nvidia_rs')
                else:
                    (sysdir / 'module' / name).mkdir()
            command = [shutil.which('bwrap'), '--unshare-all', '--die-with-parent',
                       '--ro-bind', '/usr', '/usr', '--symlink', 'usr/bin', '/bin',
                       '--symlink', 'usr/lib', '/lib', '--symlink', 'usr/lib64', '/lib64',
                       '--dev', '/dev', '--proc', '/proc',
                       '--ro-bind', str(sysdir), '/sys',
                       '--ro-bind', str(ROOT / 'tools/bind_dev_nodes.sh'), '/work/bind_dev_nodes.sh',
                       '--chdir', '/work', '--clearenv', '--setenv', 'PATH', '/usr/bin:/bin',
                       '/bin/bash', '/work/bind_dev_nodes.sh', '--bind']
            proc = subprocess.run(command, capture_output=True, text=True, timeout=30)
            return proc.returncode, proc.stdout + proc.stderr

    def test_its_own_links_do_not_read_as_a_stock_module(self):
        rc, out = self.decide(('nvidia', 'nvidia_uvm'))
        self.assertEqual(rc, 1, out)
        self.assertNotIn('stock NVIDIA kernel module', out)
        self.assertIn('/dev/nvidia-rs-rmapi-ctl not found', out)

    def test_a_real_directory_still_aborts(self):
        rc, out = self.decide(('nvidia', 'nvidia_uvm', 'nvidia_drm'))
        self.assertEqual(rc, 1, out)
        self.assertIn('stock NVIDIA kernel module', out)

if __name__ == '__main__':
    unittest.main()
