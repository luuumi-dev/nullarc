"""Run the phx-power-tune daemon, installer and uninstaller offline.

Every system command the scripts call is replaced through PATH, and the system paths of
install.sh / uninstall.sh are rewritten into a temporary tree (as test_install_safety.py does),
so nothing here reaches the host's sysctls, launchd or /Library.
"""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
KIT = ROOT / 'tools/phx-power-tune'
LABEL = 'local.nullarc.phx-power-tune'

# One fake answers as every command, by the name it is called under. The sysctl tree is one
# "name=value" line per node in $FAKE/sysctl; every accepted write is appended to $FAKE/writes.
# A key that starts with "_" is a direction for the fake, not a sysctl: "_ws" is the WindowServer
# pid (empty: none), "_trip" a node that changes to 1 as soon as the PM policy was written
# ("_ws": WindowServer goes away), "_refuse" a node whose writes fail.
FAKE = r"""
import os, sys
from pathlib import Path
base = Path(os.environ['FAKE'])
name = Path(sys.argv[0]).name
args = sys.argv[1:]


def tree():
    nodes = [line.split('=', 1) for line in (base / 'sysctl').read_text().splitlines()]
    return dict(nodes)


def fail(message):
    # stderr: the daemon and the installer discard it, the test shows it.
    sys.stderr.write('fake: ' + message + '\n')
    sys.exit(2)


if name == 'sysctl':
    state = tree()
    if args[:1] == ['-w']:
        refused = False
        for assignment in args[1:]:
            key, value = assignment.split('=', 1)
            if key not in state or key == state.get('_refuse'):
                sys.stderr.write("sysctl: unknown oid '" + key + "'\n")
                refused = True
                continue
            state[key] = value
            with (base / 'writes').open('a') as log:
                log.write(assignment + '\n')
            if key == 'debug.phx_pm_mode' and '_trip' in state:
                if state['_trip'] == '_ws':
                    state['_ws'] = ''
                else:
                    state[state['_trip']] = '1'
        (base / 'sysctl').write_text(
            ''.join(key + '=' + value + '\n' for key, value in state.items()))
        sys.exit(1 if refused else 0)  # the real sysctl fails on an unknown oid
    if args[:1] == ['-n']:
        if len(args) != 2:
            fail('unexpected sysctl call: ' + repr(args))
        if args[1] not in state:
            sys.stderr.write('unknown oid: ' + args[1] + '\n')
            sys.exit(1)
        print(state[args[1]])
        sys.exit(0)
    fail('unexpected sysctl call: ' + repr(args))
if name == 'pgrep':
    state = tree()
    if args in (['-x', 'WindowServer'], ['-qx', 'WindowServer']):
        if not state['_ws']:
            sys.exit(1)
        if not any(a.startswith('-q') for a in args):  # -q is silent, like the real pgrep
            print(state['_ws'])
        sys.exit(0)
    fail('unexpected pgrep call: ' + repr(args))
if name == 'id':
    if args == ['-u']:
        print(os.environ['FAKE_UID'])
        sys.exit(0)
    fail('unexpected id call: ' + repr(args))
if name == 'sleep':
    # A kill switch that appears while the daemon is still waiting for the boot to settle.
    if os.environ.get('FAKE_SLEEP_KILL'):
        Path(os.environ['FAKE_SLEEP_KILL']).touch()
    os.execv('/bin/sleep', ['/bin/sleep'] + args)
if name == 'install':
    # The real install(1) without the owner change, so the test runs unprivileged.
    rest, skip = [], False
    for arg in args:
        if skip:
            skip = False
        elif arg in ('-o', '-g'):
            skip = True
        else:
            rest.append(arg)
    os.execv('/usr/bin/install', ['/usr/bin/install'] + rest)
if name == 'chown':
    sys.exit(0)
if name == 'launchctl':
    with (base / 'launchctl').open('a') as log:
        log.write(' '.join(args) + '\n')
    sys.exit(1 if args and args[0] == 'bootout' else 0)
fail('unexpected command: ' + name + ' ' + repr(args))
"""

# A boot that finished bringing the GPU up, with nothing written yet: the sysctls of #14
# (PhxBringup build 37) and #21 (PhxCPPC) at their defaults. A node left out is refused on write
# and reads as unknown, like on a machine without that kext.
READY = {
    '_ws': '100',                       # WindowServer pid, empty: none running
    'kern.safeboot': '0',
    'debug.phx_pm_state': '1',          # 1 running; missing without #14
    'debug.phx_pm_errors': '0',
    'debug.phx_pm_gfx_max': '0',
    'debug.phx_pm_mode': '0',
    'debug.phx_pm_cg': '1',
    'debug.phx_pm_cg_state': '1',
    'debug.phx_pm_hardmin': '0',
    'debug.phx_pm_softmax': '0',
    'debug.phx_pm_gfxclk': '800',
    'debug.phx_pm_busy': '0',
    'debug.phx_pm_socket_mw': '5000',
    'debug.phx_pm_vdd_mw': '500',
    'debug.phx_pm_throttler': '0',
    'debug.phx_hang_kills': '0',
    'debug.phx_cppc_supported': '1',    # missing without #21
    'debug.phx_cppc_enable': '0',
    'debug.phx_cppc_boost': '1',
    'debug.phx_cppc_min': '-2',
    'debug.phx_cppc_max': '-2',
    'debug.phx_cppc_epp': '128',
    'debug.phx_cppc_apply': '0',
}
PM_WRITES = ['debug.phx_pm_gfx_max=0', 'debug.phx_pm_cg=1', 'debug.phx_pm_mode=1']
CPPC_WRITES = ['debug.phx_cppc_enable=1', 'debug.phx_cppc_boost=1', 'debug.phx_cppc_min=-2',
               'debug.phx_cppc_max=-2', 'debug.phx_cppc_epp=128', 'debug.phx_cppc_apply=1']
DEFAULT_WRITES = PM_WRITES + CPPC_WRITES
PM_REVERT = ['debug.phx_pm_gfx_max=0', 'debug.phx_pm_mode=0', 'debug.phx_pm_cg=0']


class Sandbox:
    """A temporary tree with the fake commands in front of PATH."""

    def __init__(self, base):
        self.base = base
        self.fake = base / 'fake'
        self.fake.mkdir()
        self.writes = self.fake / 'writes'
        self.writes.write_text('')
        self.launchctl_log = self.fake / 'launchctl'
        self.launchctl_log.write_text('')
        commands = base / 'bin'
        commands.mkdir()
        fake = commands / 'fake'
        fake.write_text('#!' + sys.executable + '\n' + FAKE)
        fake.chmod(0o755)
        for command in ('sysctl', 'pgrep', 'id', 'sleep', 'launchctl', 'install', 'chown'):
            (commands / command).symlink_to(fake)
        self.env = dict(os.environ, FAKE=str(self.fake), FAKE_UID='0', PHX_TUNE_GUARD_S='0',
                        PHX_TUNE_WAIT_MAX='2', PATH=str(commands) + ':/usr/bin:/bin')
        self.off = base / 'Users/Shared/gpu/phxpm-off'
        self.mark = base / 'var/db/phxboot.pending'
        self.log = base / 'var/log/phx-power-tune.log'
        self.conf = base / 'Library/Preferences' / (LABEL + '.conf')

    def sysctl(self, **changes):
        (self.fake / 'sysctl').write_text(
            ''.join(k + '=' + v + '\n' for k, v in dict(READY, **changes).items()))


class SyntaxTest(unittest.TestCase):
    def test_scripts_parse_and_plist_is_valid(self):
        for script in sorted(KIT.glob('*.sh')):
            with self.subTest(script=script.name):
                subprocess.run(['bash', '-n', str(script)], check=True)
        subprocess.run(['plutil', '-lint', str(KIT / (LABEL + '.plist'))], check=True,
                       stdout=subprocess.DEVNULL)

    def test_plist_runs_the_installed_script_once_at_load(self):
        plist = json.loads(subprocess.run(
            ['plutil', '-convert', 'json', '-o', '-', str(KIT / (LABEL + '.plist'))],
            check=True, capture_output=True, text=True).stdout)
        self.assertEqual(plist['Label'], LABEL)
        self.assertIs(plist['KeepAlive'], False)
        self.assertIs(plist['RunAtLoad'], True)
        self.assertEqual(plist['ProgramArguments'],
                         ['/bin/bash', '/Library/Application Support/Nullarc/phx-power-tune.sh'])

    def test_shipped_config_matches_the_script_defaults(self):
        config = {}
        for line in (KIT / (LABEL + '.conf')).read_text().splitlines():
            line = line.split('#')[0].strip()
            if line:
                key, value = line.split('=')
                config[key] = int(value)
        script = (KIT / 'phx-power-tune.sh').read_text()
        for key, value in config.items():
            with self.subTest(key=key):
                self.assertRegex(script, r'(?m)^' + key + '=' + str(value) + r'$')
        self.assertEqual(sorted(config), sorted([
            'PM_CG', 'PM_MODE', 'PM_GFX_MAX', 'CPPC_ENABLE', 'CPPC_BOOST', 'CPPC_MIN', 'CPPC_MAX',
            'CPPC_EPP']))


class TuneTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.sandbox = Sandbox(Path(self._tmp.name))
        for path in (self.sandbox.off, self.sandbox.mark, self.sandbox.log, self.sandbox.conf):
            path.parent.mkdir(parents=True, exist_ok=True)

    def tearDown(self):
        self._tmp.cleanup()

    def tune(self, conf=None, uid='0', dry_run=False, kill_during_wait=False, wait_max='2', **sysctl):
        """Run the real daemon. conf=None means no config file."""
        self.sandbox.sysctl(**sysctl)
        self.sandbox.conf.unlink(missing_ok=True)
        if conf is not None:
            self.sandbox.conf.write_text(conf)
        s = self.sandbox
        s.writes.write_text('')
        s.log.unlink(missing_ok=True)
        env = dict(s.env, FAKE_UID=uid, PHX_TUNE_DRY_RUN='1' if dry_run else '0',
                   PHX_TUNE_WAIT_MAX=wait_max,
                   PHX_TUNE_CONF=str(s.conf), PHX_TUNE_OFF=str(s.off), PHX_TUNE_MARK=str(s.mark),
                   PHX_TUNE_LOG=str(s.log),
                   FAKE_SLEEP_KILL=str(s.off) if kill_during_wait else '')
        result = subprocess.run(['bash', str(KIT / 'phx-power-tune.sh')], env=env,
                                capture_output=True, text=True, timeout=30)
        log = s.log.read_text()
        # What the script prints and what it appends to its log are the same lines.
        self.assertEqual([l.split('] ', 1)[1] for l in log.splitlines()],
                         [l.split('] ', 1)[1] for l in result.stdout.splitlines()])
        self.assertEqual(result.stderr, '')
        return result, s.writes.read_text().splitlines(), log

    def check_exit_zero(self, result, log):
        self.assertEqual(result.returncode, 0, log)

    def test_defaults_apply_gpu_pm_then_cpu_cppc(self):
        result, writes, log = self.tune()
        self.check_exit_zero(result, log)
        self.assertEqual(writes, DEFAULT_WRITES)
        self.assertIn('GPU PM OK: cg=1', log)
        self.assertIn('CPU CPPC OK', log)
        self.assertTrue(log.rstrip().endswith('] done'), log)

    def test_default_config_dry_run_writes_nothing(self):
        for conf in (None, (KIT / (LABEL + '.conf')).read_text()):
            with self.subTest(config='shipped' if conf else 'built-in'):
                result, writes, log = self.tune(conf=conf, uid='501', dry_run=True)
                self.check_exit_zero(result, log)
                self.assertEqual(writes, [])
                self.assertEqual([l.split('sysctl -w ')[1] for l in log.splitlines()
                                  if 'DRY_RUN: sysctl -w ' in l], DEFAULT_WRITES)
                self.assertIn('dry-run complete', log)

    def test_custom_config_overrides_the_defaults(self):
        result, writes, log = self.tune(conf='PM_CG=0\nPM_MODE=2\nPM_GFX_MAX=1200\n'
                                         'CPPC_BOOST=0\nCPPC_MIN=44\nCPPC_EPP=192\n')
        self.check_exit_zero(result, log)
        self.assertEqual(writes, [
            'debug.phx_pm_gfx_max=1200', 'debug.phx_pm_cg=0', 'debug.phx_pm_mode=2',
            'debug.phx_cppc_enable=1', 'debug.phx_cppc_boost=0', 'debug.phx_cppc_min=44',
            'debug.phx_cppc_max=-2', 'debug.phx_cppc_epp=192', 'debug.phx_cppc_apply=1'])

    def test_cppc_can_be_switched_off(self):
        result, writes, log = self.tune(conf='CPPC_ENABLE=0\n')
        self.check_exit_zero(result, log)
        self.assertEqual(writes, PM_WRITES)
        self.assertIn('PhxCPPC skipped (supported=1, CPPC_ENABLE=0)', log)

    def test_malformed_and_out_of_range_values_keep_the_defaults(self):
        conf = '\n'.join(['# comment', '', 'PM_CG=2', 'PM_MODE=-1', 'PM_GFX_MAX=4001',
                          'PM_GFX_MAX=2700 MHz', 'PM_MODE=1+1', 'CPPC_ENABLE=',
                          'CPPC_BOOST=on', 'CPPC_MIN=-3', 'CPPC_MAX=256', 'CPPC_EPP=300',
                          'CPPC_EPP=128; reboot', 'UNKNOWN_KEY=1', 'NOVALUE'])
        result, writes, log = self.tune(conf=conf)
        self.check_exit_zero(result, log)
        self.assertEqual(writes, DEFAULT_WRITES)
        for warning in ['PM_CG out of range: 2', 'PM_MODE out of range: -1',
                        'PM_GFX_MAX out of range: 4001', 'ignoring non-integer CPPC_ENABLE=',
                        'CPPC_MIN out of range: -3', 'CPPC_MAX out of range: 256',
                        'CPPC_EPP out of range: 300', 'ignoring non-integer PM_GFX_MAX=2700MHz',
                        'ignoring non-integer PM_MODE=1+1', 'ignoring non-integer CPPC_BOOST=on',
                        'ignoring non-integer CPPC_EPP=128;reboot', 'unknown config key UNKNOWN_KEY']:
            with self.subTest(warning=warning):
                self.assertIn('WARN: ' + warning, log)
        self.assertNotIn('NOVALUE', log)

    def test_kill_switch_writes_nothing(self):
        self.sandbox.off.touch()
        result, writes, log = self.tune()
        self.check_exit_zero(result, log)
        self.assertEqual(writes, [])
        self.assertIn('kill switch present', log)
        self.assertNotIn('target config', log)

    def test_kill_switch_appearing_during_the_wait_stops_before_any_write(self):
        result, writes, log = self.tune(kill_during_wait=True, **{'debug.phx_pm_state': ''})
        self.check_exit_zero(result, log)
        self.assertEqual(writes, [])
        self.assertIn('kill switch appeared during wait', log)
        self.assertNotIn('GPU PM OK', log)

    def test_safe_boot_writes_nothing(self):
        result, writes, log = self.tune(**{'kern.safeboot': '1'})
        self.check_exit_zero(result, log)
        self.assertEqual(writes, [])
        self.assertIn('safe boot detected', log)

    def test_non_root_is_refused_before_anything_is_written(self):
        result, writes, log = self.tune(uid='501')
        self.assertEqual(result.returncode, 1)
        self.assertEqual(writes, [])
        self.assertIn('ERROR: must run as root', log)

    def test_daemon_waits_for_phxboot_windowserver_and_both_kexts(self):
        # The wait is a delay, not a gate: while phxboot is still bringing the GPU up, or
        # WindowServer or a kext's sysctl is not there, the daemon uses the whole budget. Once it
        # is over it applies what the running kexts have (pinned in the tests that follow), so a
        # boot without #14 or #21 still gets the other tuning.
        for block, sysctl in [('phxboot still pending', {}),
                              ('no WindowServer', {'_ws': ''}),
                              ('no #14 sysctls', {'debug.phx_pm_state': ''}),
                              ('no #21 sysctls', {'debug.phx_cppc_supported': ''})]:
            with self.subTest(block=block):
                self.sandbox.mark.unlink(missing_ok=True)
                if block == 'phxboot still pending':
                    self.sandbox.mark.touch()
                result, writes, log = self.tune(wait_max='2', **sysctl)
                self.check_exit_zero(result, log)
                self.assertIn('post-wait (2s)', log)
                self.assertIn('post-wait (2s): phxboot_pending=%d' % (1 if block.startswith('phxboot') else 0), log)

    def test_once_everything_is_there_it_does_not_wait(self):
        result, writes, log = self.tune()
        self.check_exit_zero(result, log)
        self.assertIn('post-wait (0s)', log)
        self.assertEqual(writes, DEFAULT_WRITES)

    def test_without_the_pm_sysctls_only_cpu_cppc_is_applied(self):
        result, writes, log = self.tune(**{'debug.phx_pm_state': ''})
        self.check_exit_zero(result, log)
        self.assertEqual(writes, CPPC_WRITES)
        self.assertIn('WARN: debug.phx_pm_state=missing; skipping GPU PM', log)

    def test_without_the_cppc_sysctls_only_gpu_pm_is_applied(self):
        result, writes, log = self.tune(**{'debug.phx_cppc_supported': ''})
        self.check_exit_zero(result, log)
        self.assertEqual(writes, PM_WRITES)
        self.assertIn('PhxCPPC skipped (supported=missing', log)

    def test_health_guard_reverts_gpu_pm_on_a_new_fault_or_a_dead_windowserver(self):
        for trip in ('debug.phx_pm_errors', 'debug.phx_hang_kills', '_ws'):
            with self.subTest(trip=trip):
                result, writes, log = self.tune(_trip=trip)
                self.check_exit_zero(result, log)
                self.assertIn('ERROR: GPU PM health guard tripped', log)
                self.assertEqual(writes, PM_WRITES + PM_REVERT + CPPC_WRITES)
                self.assertNotIn('GPU PM OK', log)

    def test_counters_that_were_not_zero_before_are_left_alone(self):
        for field in ('debug.phx_pm_errors', 'debug.phx_hang_kills'):
            with self.subTest(field=field):
                result, writes, log = self.tune(**{field: '1'})
                self.check_exit_zero(result, log)
                self.assertIn('non-zero pre-existing faults', log)
                self.assertEqual(writes, CPPC_WRITES)

    def test_a_write_the_kext_refuses_is_reported_and_the_rest_is_still_applied(self):
        # A kext that rejects the value: the node answers, the write fails.
        result, writes, log = self.tune(conf='PM_MODE=2\n', _refuse='debug.phx_pm_mode')
        self.check_exit_zero(result, log)
        self.assertIn('WARN: failed setting debug.phx_pm_mode', log)
        self.assertNotIn('debug.phx_pm_mode=2', writes)
        self.assertIn('debug.phx_pm_cg=1', writes)


class InstallTest(unittest.TestCase):
    """The real install.sh and uninstall.sh, with their system paths inside a temporary tree."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.sandbox = Sandbox(self.base)
        for name in ('Library/LaunchDaemons', 'Library/Preferences', 'Library/Application Support'):
            (self.base / name).mkdir(parents=True)
        self.support = self.base / 'Library/Application Support/Nullarc'
        self.installed = self.support / 'phx-power-tune.sh'
        self.plist = self.base / 'Library/LaunchDaemons' / (LABEL + '.plist')
        self.kit = self.base / 'kit'
        self.kit.mkdir()
        for name in ('phx-power-tune.sh', 'install.sh', 'uninstall.sh'):
            source = (KIT / name).read_text()
            # Rewrite literals only in this isolated copy; no production path overrides.
            source = re.sub(r'/(Library|System|Users|var|tmp)/',
                            lambda match: str(self.base) + match.group(0), source)
            (self.kit / name).write_text(source)
        for name in (LABEL + '.conf', LABEL + '.plist'):
            (self.kit / name).write_bytes((KIT / name).read_bytes())

    def tearDown(self):
        self._tmp.cleanup()

    def install(self, uid='0'):
        return subprocess.run(['bash', str(self.kit / 'install.sh')], env=dict(
            self.sandbox.env, FAKE_UID=uid), capture_output=True, text=True, timeout=30)

    def uninstall(self, *args, uid='0'):
        return subprocess.run(['bash', str(self.kit / 'uninstall.sh'), *args], env=dict(
            self.sandbox.env, FAKE_UID=uid), capture_output=True, text=True, timeout=30)

    def launchctl(self):
        return self.sandbox.launchctl_log.read_text().splitlines()

    def test_install_refuses_without_root_and_touches_nothing(self):
        result = self.install(uid='501')
        self.assertEqual(result.returncode, 1)
        self.assertIn('ERROR: run as root', result.stderr)
        self.assertFalse(self.support.exists())
        self.assertFalse(self.sandbox.conf.exists())
        self.assertEqual(self.launchctl(), [])

    def test_uninstall_refuses_without_root_and_touches_nothing(self):
        self.sandbox.conf.write_text('PM_CG=0\n')
        result = self.uninstall('--revert-runtime', uid='501')
        self.assertEqual(result.returncode, 1)
        self.assertIn('ERROR: run as root', result.stderr)
        self.assertEqual(self.sandbox.conf.read_text(), 'PM_CG=0\n')
        self.assertEqual(self.launchctl(), [])
        self.assertEqual(self.sandbox.writes.read_text(), '')

    def test_install_bootstraps_the_daemon_and_keeps_an_existing_config(self):
        self.sandbox.conf.write_text('PM_CG=0\n')
        result = self.install()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('KEEPING EXISTING CONFIG', result.stdout)
        self.assertIn('INSTALLED AND BOOTSTRAPPED: system/' + LABEL, result.stdout)
        self.assertEqual(self.sandbox.conf.read_text(), 'PM_CG=0\n')
        self.assertInstalled()
        self.assertEqual(self.launchctl(), ['bootout system/' + LABEL,
                                            'bootstrap system ' + str(self.plist)])

    def assertInstalled(self):
        self.assertEqual(self.installed.read_bytes(), (self.kit / 'phx-power-tune.sh').read_bytes())
        self.assertEqual(oct(self.installed.stat().st_mode & 0o777), '0o755')
        self.assertEqual(self.plist.read_bytes(), (KIT / (LABEL + '.plist')).read_bytes())

    def test_install_writes_the_default_config_when_there_is_none(self):
        result = self.install()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.sandbox.conf.read_text(), (KIT / (LABEL + '.conf')).read_text())
        self.assertEqual(oct(self.sandbox.conf.stat().st_mode & 0o777), '0o644')
        self.assertNotIn('KEEPING', result.stdout)

    def test_reinstall_replaces_the_script_and_the_plist(self):
        self.install()
        self.installed.write_text('old\n')
        self.plist.write_text('old\n')
        result = self.install()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertInstalled()

    def test_uninstall_removes_the_daemon_its_files_and_the_runtime_is_kept(self):
        self.sandbox.sysctl(**{'debug.phx_pm_gfx_max': '1200', 'debug.phx_pm_mode': '1',
                               'debug.phx_pm_cg': '1'})
        self.install()
        (self.support / 'other').write_text('left alone\n')
        result = self.uninstall()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('UNINSTALLED: ' + LABEL, result.stdout)
        for path in (self.installed, self.sandbox.conf, self.plist):
            self.assertFalse(path.exists(), path)
        self.assertTrue((self.support / 'other').exists())  # only removed when empty
        self.assertEqual(self.launchctl()[-1], 'bootout system/' + LABEL)
        self.assertEqual(self.sandbox.writes.read_text(), '')
        self.assertNotIn('REVERTED', result.stdout)

    def test_reinstall_after_uninstall_works(self):
        self.install()
        self.uninstall()
        self.assertFalse(self.support.exists())
        result = self.install()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(self.installed.exists() and self.plist.exists())

    def test_revert_runtime_puts_the_pm_sysctls_back(self):
        self.sandbox.sysctl(**{'debug.phx_pm_gfx_max': '1200', 'debug.phx_pm_mode': '1',
                               'debug.phx_pm_cg': '1'})
        self.install()
        result = self.uninstall('--revert-runtime')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('REVERTED RUNTIME GPU PM TO DEFAULTS', result.stdout)
        self.assertEqual(self.sandbox.writes.read_text().splitlines(), PM_REVERT)


if __name__ == '__main__':
    unittest.main(verbosity=2)
