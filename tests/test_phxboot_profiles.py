"""Exercise the same profile resolver phxboot uses, without macOS services or hardware."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[1]


def shell_function(source, signature):
    start=source.index(signature)
    brace=source.index('{',start)
    depth=1
    end=brace+1
    while depth:
        depth += (source[end]=='{')-(source[end]=='}')
        end += 1
    return source[start:end]


class BootProfileTest(unittest.TestCase):
    def test_release_requires_fresh_panel_frames_and_clean_window(self):
        source=(ROOT/'tools/phxctl/phxboot.sh').read_text()
        block=source[source.index('    reports() {'):source.index('\n}\n# The panel')]
        for frames, crashes, persistent, expected in [
            ('8',0,True,'armed'), ('7',0,True,'off'), ('unknown',0,True,'off'),
            ('8',1,True,'off'), ('8',3,True,'failed'), ('8',-3,True,'failed'), ('8',0,False,'once')]:
            with self.subTest(frames=frames, crashes=crashes, persistent=persistent), tempfile.TemporaryDirectory() as tmp:
                if persistent:
                    (Path(tmp)/'phxboot-m2').touch()
                script=r'''
launchctl() { echo "successive crashes = $((tick ? LAUNCH_CRASHES : 0))"; }
G=$PWD; MARK=$G/pending; OFF=$G/off; DR=$G
touch "$MARK"
tick=0
sleep() { [ -e "$MARK" ] || exit 10; ((++tick)); }
sync() { :; }
release() { :; }
pgrep() { echo 123; }
sysctl() { if ((tick)); then echo "$1_FRAME"; else echo 7; fi; }
ls() {
    if ((tick)); then
        echo WindowServer_a.spin
        for ((i=0;i<CRASHES;i++)); do echo WindowServer_$i.ips; done
    fi
    return 0
}
m2_fail() { echo failed; exit 0; }
nvram() { [[ $tick == 18 && ! -e "$MARK" && $1 == phxfb-boot=1 ]] || exit 11; touch armed; }
nv_commit() { :; }
'''.replace('$1_FRAME',frames).replace('LAUNCH_CRASHES',str(max(0,-crashes))).replace('CRASHES',str(max(0,crashes)))+block+'''
[ ! -e "$MARK" ] || exit 12
if [ -e armed ]; then echo armed; elif [ -e off ]; then echo off; else echo once; fi
'''
                result=subprocess.run(['bash','-c',script],cwd=tmp,capture_output=True,text=True,timeout=10)
                self.assertEqual(result.returncode,0,result.stderr)
                self.assertEqual(result.stdout.splitlines()[-1],expected,result.stdout)

    def test_windowserver_policy_precedes_wildcard(self):
        source=(ROOT/'tools/phxctl/phxboot.sh').read_text()
        block=source[source.index('apps_only() {'):source.index('resolve_profile_mode() {')]
        for profile,m2,rule in [('full-accel',1,'!WindowServer'),('full-accel',0,'-WindowServer'),
                                ('display-only',1,None)]:
            with tempfile.TemporaryDirectory() as tmp:
                allow=Path(tmp)/'allow'
                script=block+f'PROFILE={profile}; M2={m2}; ALLOW="$1"; select_apps'
                subprocess.run(['bash','-c',script,'test',str(allow)],check=True)
                lines=allow.read_text().splitlines()
                if rule:
                    self.assertLess(lines.index(rule),lines.index('*'))
                else:
                    self.assertNotIn('*',lines)
                    self.assertNotIn('!WindowServer',lines)

    def test_display_only_never_claims_or_rearms(self):
        source=(ROOT/'tools/phxctl/phxboot.sh').read_text()
        for panel in (True,False):
            with self.subTest(panel=panel), tempfile.TemporaryDirectory() as tmp:
                script=r'''
G=$PWD; DR=$PWD; MARK=$PWD/pending; OFF=$PWD/off; ALLOW=$PWD/allow
PROFILE=display-only; MODE_EFFECTIVE=cpu-fallback
sleep() { :; }
sync() { :; }
launchctl() { echo 'runs = 1'; }
sysctl() {
    echo "$*" >> calls
    if [ "$*" = "-n debug.phxfb_hold" ]; then
        [ -f ready ] || { touch ready; return 1; }
        echo 1
    fi
    if [ "$*" = "-w debug.phxfb_hold=0" ]; then touch released; fi
    return 0
}
pgrep() { echo 199; }
shutdown() { echo shutdown >> calls; }
nvram() { echo nvram >> calls; }
ioreg() {
    echo '<class IOFramebuffer, registered>'
    if [ "$1" = -rc ] && [ "$2" = PhxAMDFB ] && [ "$PANEL" = yes ]; then
        echo '<class PhxAMDFB, registered>'
        if [ "$3" = -d2 ] && [ -f released ]; then echo IOFramebufferUserClient; fi
    fi
}
'''
                script+='PANEL='+('yes' if panel else 'no')+'\n'
                script+=source[source.index('release() {'):source.index('PROFILE=$(cat')]
                script+=source[source.index('m2_fail() {'):source.index('for i in $(seq 1 60)')]+'exit 42\n'
                result=subprocess.run(['bash','-c',script],cwd=tmp,capture_output=True,text=True,timeout=8)
                self.assertEqual(result.returncode,0,result.stderr)
                calls=(Path(tmp)/'calls').read_text()
                self.assertEqual(calls.count('-n debug.phxfb_hold'),2 if panel else 0)
                self.assertIn('debug.phxfb_hold=0',calls)
                self.assertNotIn('shutdown',calls)
                self.assertNotIn('nvram',calls)
                self.assertNotIn('debug.nvaccelfb',calls)
                self.assertFalse((Path(tmp)/'pending').exists())
                self.assertEqual((Path(tmp)/'off').exists(),panel)

    def test_profile_mode_resolution(self):
        source=(ROOT/'tools/phxctl/phxboot.sh').read_text()
        function=shell_function(source,'resolve_profile_mode() {')
        cases=[
            ('full-accel','auto','full-accel','gpu-copy'),
            ('display-only','auto','display-only','cpu-fallback'),
            ('full-accel','direct-scanout','full-accel','cpu-fallback'),
            ('full-accel','cpu-fallback','full-accel','cpu-fallback'),
            ('full-accel','diagnostic','full-accel','diagnostic'),
            ('bringup-diagnostic','gpu-copy','bringup-diagnostic','cpu-fallback'),
            ('off','gpu-copy','off','cpu-fallback'),
            ('bogus','bogus','off','cpu-fallback'),
        ]
        for profile,mode,want_profile,want_mode in cases:
            with self.subTest(profile=profile,mode=mode), tempfile.TemporaryDirectory() as tmp:
                script=Path(tmp)/'test.sh'
                script.write_text(function+f'\nresolve_profile_mode "{profile}" "{mode}"\nprintf "%s|%s\\n" "$PROFILE" "$MODE_EFFECTIVE"\n')
                result=subprocess.run(['bash',str(script)],capture_output=True,text=True,timeout=2)
                self.assertEqual(result.returncode,0,result.stderr)
                self.assertTrue(result.stdout.rstrip().endswith(want_profile+'|'+want_mode),result.stdout)


if __name__=='__main__':
    unittest.main()
