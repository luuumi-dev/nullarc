import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PROFILES = ('off', 'bringup-diagnostic', 'display-only', 'full-accel', 'recovery-framebuffer')


class ProfileManifestTests(unittest.TestCase):
    def test_all_profiles_have_readable_manifests_and_hashes(self):
        with tempfile.TemporaryDirectory() as tmp:
            state = Path(tmp) / 'profile'
            state.write_text('full-accel\n')
            env = dict(os.environ, PHX_PROFILE_PATH=str(state))
            for profile in PROFILES:
                result = subprocess.run(['bash', str(ROOT / 'tools/phxctl/profile-manifest.sh'), profile],
                                        cwd=ROOT, env=env, text=True, capture_output=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn(f'profile={profile}', result.stdout)
                self.assertIn('profile-state=full-accel', result.stdout)
                self.assertIn('activation=', result.stdout)
                for line in result.stdout.splitlines():
                    if line.startswith('source sha256 '):
                        self.assertRegex(line, r'^source sha256 [0-9a-f]{64} src/')
            recovery = subprocess.run(['bash', str(ROOT / 'tools/phxctl/profile-manifest.sh'), 'recovery-framebuffer'],
                                      cwd=ROOT, env=env, text=True, capture_output=True)
            self.assertIn('Recovery KC integration is not present', recovery.stdout)

    def test_unknown_profile_is_rejected(self):
        result = subprocess.run(['bash', str(ROOT / 'tools/phxctl/profile-manifest.sh'), 'unknown'],
                                cwd=ROOT, text=True, capture_output=True)
        self.assertEqual(result.returncode, 2)
        self.assertIn('unknown profile', result.stderr)


if __name__ == '__main__':
    unittest.main()
