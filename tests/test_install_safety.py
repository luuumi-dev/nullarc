"""Run the production scripts with system paths redirected into a temporary tree."""
import os
import re
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class CollectionSafety(unittest.TestCase):
    def run_case(self, create=0, inspect=0, backup_failure=False):
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            kc = base / 'Library/KernelCollections/AuxiliaryKernelExtensions.kc'
            kc.parent.mkdir(parents=True)
            kc.write_text('working collection')
            (base / 'Library/Extensions/PhxAccel.kext').mkdir(parents=True)
            commands = base / 'bin'
            commands.mkdir()
            def command(name, body):
                file = commands / name
                file.write_text('#!/bin/bash\n' + body)
                file.chmod(0o755)
            command('kmutil', '''if [ "$1" = create ]; then
while [ "$1" != -A ]; do shift; done
printf candidate > "$2"
exit "$CREATE_STATUS"
fi
printf 'com.luuumi.PhxAccel 0.1\\n'
exit "$INSPECT_STATUS"
''')
            if backup_failure:
                command('cp', 'exit 1\n')
            source = (ROOT / 'tools/phxctl/kinst.sh').read_text()
            # Rewrite literals only in this isolated copy; no production path overrides.
            source = re.sub(r'/(Library|System|Users|tmp)/',
                            lambda match: str(base) + match.group(0), source)
            (base / 'tmp').mkdir()
            script = base / 'kinst.sh'
            script.write_text(source)
            env = dict(os.environ, PATH=str(commands) + ':' + os.environ['PATH'],
                       CREATE_STATUS=str(create), INSPECT_STATUS=str(inspect),
                       BK=str(base / 'backup'))
            result = subprocess.run(['bash', str(script)], env=env, capture_output=True, text=True)
            return result, kc.read_text()

    def test_failed_create_keeps_working_collection(self):
        result, contents = self.run_case(create=1)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(contents, 'working collection')

    def test_failed_inspection_keeps_working_collection(self):
        result, contents = self.run_case(inspect=1)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(contents, 'working collection')

    def test_failed_backup_keeps_working_collection(self):
        result, contents = self.run_case(backup_failure=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(contents, 'working collection')

    def test_success_publishes_candidate(self):
        result, contents = self.run_case()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(contents, 'candidate')


class UninstallSafety(unittest.TestCase):
    def test_failed_rebuild_keeps_collection_and_recovery_files(self):
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            kc = base / 'Library/KernelCollections/AuxiliaryKernelExtensions.kc'
            kc.parent.mkdir(parents=True)
            kc.write_text('working collection')
            gpu = base / 'Users/Shared/gpu'
            gpu.mkdir(parents=True)
            builder = gpu / 'kinst.sh'
            builder.write_text('#!/bin/bash\nexit 1\n')
            builder.chmod(0o755)
            (base / 'Library/LaunchDaemons').mkdir()
            commands = base / 'bin'
            commands.mkdir()
            for name, body in [('id', 'echo 0'), ('nvram', 'exit 0')]:
                file = commands / name
                file.write_text('#!/bin/bash\n' + body + '\n')
                file.chmod(0o755)
            source = (ROOT / 'install/uninstall.sh').read_text()
            source = re.sub(r'/(Library|System|Users|var)/',
                            lambda match: str(base) + match.group(0), source)
            script = base / 'uninstall.sh'
            script.write_text(source)
            result = subprocess.run(['bash', str(script)], capture_output=True, text=True,
                                    env=dict(os.environ, PATH=str(commands) + ':' + os.environ['PATH']))
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(kc.read_text(), 'working collection')
            self.assertTrue(builder.exists())


    def test_missing_builder_rebuilds_without_dropping_other_kexts_or_user_files(self):
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            kc = base / 'Library/KernelCollections/AuxiliaryKernelExtensions.kc'
            kc.parent.mkdir(parents=True)
            kc.write_text('working collection')
            (base / 'Library/Extensions/PhxAccel.kext').mkdir(parents=True)
            (base / 'Library/LaunchDaemons').mkdir()
            gpu = base / 'Users/Shared/gpu'
            (gpu / 'backup').mkdir(parents=True)
            (gpu / 'backup/aux.kc.manual').write_text('user backup')
            (gpu / 'custom.txt').write_text('keep me')
            (gpu / 'phxboot.sh').write_text('script')
            commands = base / 'bin'
            commands.mkdir()
            for name, body in [('id', 'echo 0'), ('nvram', 'exit 0')]:
                file = commands / name
                file.write_text('#!/bin/bash\n' + body + '\n')
                file.chmod(0o755)
            kmutil = commands / 'kmutil'
            kmutil.write_text('''#!/bin/bash
if [ "$1" = create ]; then
    while [ "$#" -gt 0 ]; do
        if [ "$1" = -A ]; then printf candidate > "$2"; exit 0; fi
        shift
    done
    exit 1
fi
if [ "$1" = inspect ]; then
    path=""
    while [ "$#" -gt 0 ]; do
        if [ "$1" = -A ]; then path=$2; break; fi
        shift
    done
    printf 'Extension Information:\\n'
    printf 'com.apple.driver.AppleHDA 1.0 /Library/Extensions/AppleHDA.kext\\n'
    printf 'org.example.thirdparty 2.0 /Library/Extensions/Third.kext\\n'
    case "$path" in
        *.phx-uninstall-new) ;;
        *) printf 'com.luuumi.PhxAccel 0.1 /Library/Extensions/PhxAccel.kext\\n' ;;
    esac
    exit 0
fi
exit 1
''')
            kmutil.chmod(0o755)
            source = (ROOT / 'install/uninstall.sh').read_text()
            source = re.sub(r'/(Library|System|Users|var)/',
                            lambda match: str(base) + match.group(0), source)
            script = base / 'uninstall.sh'
            script.write_text(source)
            result = subprocess.run(['bash', str(script), '--keep-efi'], capture_output=True, text=True,
                                    env=dict(os.environ, PATH=str(commands) + ':' + os.environ['PATH']))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(kc.read_text(), 'candidate')
            self.assertEqual((gpu / 'backup/aux.kc.manual').read_text(), 'user backup')
            self.assertEqual((gpu / 'custom.txt').read_text(), 'keep me')
            backups = list((gpu / 'backup').glob('aux.kc.uninstall-*'))
            self.assertEqual(len(backups), 1)
            self.assertEqual(backups[0].read_text(), 'working collection')
            self.assertFalse((gpu / 'phxboot.sh').exists())


class InstallAttachmentDiagnostics(unittest.TestCase):
    def check_attachment(self, registry, loaded):
        source = (ROOT / 'install/install.sh').read_text()
        start = source.index('IOR=$(ioreg -l -w0)')
        end = source.index('for f in EFI/OC/Kexts/', start)
        harness = """say() { printf '%s\\n' "$*"; }
fail() { say "$*"; FAILED=1; }
FAILED=0
ioreg() { printf '%s\\n' "$REGISTRY"; }
kmutil() { printf '%s\\n' "$LOADED"; }
""" + source[start:end] + '\nexit "$FAILED"\n'
        return subprocess.run(['bash', '-c', harness], capture_output=True, text=True,
                              env=dict(os.environ, REGISTRY=registry, LOADED=loaded))

    def test_injected_binary_without_service_explains_attachment_failure(self):
        result = self.check_attachment('', 'org.drip.PhxBringup (1.0.0)')
        self.assertEqual(result.returncode, 1)
        self.assertIn('binary is loaded, but no attached service', result.stdout)
        self.assertIn('PCI/subsystem IDs', result.stdout)
        self.assertIn('injection', result.stdout)

    def test_missing_binary_explains_opencore_configuration(self):
        result = self.check_attachment('', '')
        self.assertEqual(result.returncode, 1)
        self.assertIn('Kernel -> Add', result.stdout)

    def test_attached_service_reports_start_success(self):
        result = self.check_attachment('"phx-build" = 34', '')
        self.assertEqual(result.returncode, 0)
        self.assertIn('attached and started (build 34)', result.stdout)


if __name__ == '__main__':
    unittest.main()
