"""Exercise artifact staging without an Xcode installation."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class FrameworkArtifactTest(unittest.TestCase):
    def run_build(self, produce_binary=True, with_rive='1'):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        (root / 'scripts').mkdir()
        (root / 'ios').mkdir()
        (root / 'bin').mkdir()
        shutil.copy2(ROOT / 'scripts/build_ios_framework.sh', root / 'scripts')
        (root / 'ios/ViroKit.podspec').write_text('podspec')
        stale = root / 'ios/dist/ViroKit.framework/stale.h'
        stale.parent.mkdir(parents=True)
        stale.write_text('old header')
        xcode = root / 'bin/xcodebuild'
        xcode.write_text('''#!/bin/bash
set -eu
echo "$*" >> "$XCODEBUILD_LOG"
if [ "$1" = "-create-xcframework" ]; then
  while [ "$#" -gt 0 ]; do
    if [ "$1" = "-output" ]; then out="$2"; shift; fi
    shift
  done
  mkdir -p "$out"
  printf plist > "$out/Info.plist"
  exit 0
fi
sdk=
while [ "$#" -gt 0 ]; do
  if [ "$1" = "-derivedDataPath" ]; then build_dir="$2"; shift; fi
  if [ "$1" = "-sdk" ]; then sdk="$2"; shift; fi
  shift
done
framework="$build_dir/Build/Products/Release-$sdk/ViroKit.framework"
mkdir -p "$framework/Headers"
if [ "$PRODUCE_BINARY" = "yes" ]; then printf "binary-$sdk" > "$framework/ViroKit"; fi
''')
        xcode.chmod(0o755)
        rive = root / 'scripts/build-rive-runtime-apple.sh'
        rive.write_text('''#!/bin/bash
set -eu
mkdir -p "$(dirname "$0")/../apple/rive/out/$1"
printf archive > "$(dirname "$0")/../apple/rive/out/$1/libviro_rive_runtime.a"
''')
        rive.chmod(0o755)
        ditto = root / 'bin/ditto'
        ditto.write_text('#!/bin/bash\nset -eu\ncp -R "$1" "$2"\n')
        ditto.chmod(0o755)
        result = subprocess.run(
            ['bash', str(root / 'scripts/build_ios_framework.sh')],
            env={**os.environ, 'PATH': f"{root / 'bin'}:{os.environ['PATH']}",
                 'VIRO_WITH_RIVE': with_rive,
                 'PRODUCE_BINARY': 'yes' if produce_binary else 'no',
                 'XCODEBUILD_LOG': str(root / 'xcodebuild.log')},
            capture_output=True, text=True,
        )
        return root, result

    def test_stages_built_binary_and_removes_stale_headers(self):
        root, result = self.run_build()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((root / 'ios/dist/ViroKit.framework/ViroKit').read_text(), 'binary-iphoneos')
        self.assertTrue((root / 'ios/dist/ViroKit.xcframework/Info.plist').is_file())
        self.assertTrue((root / 'ios/dist/ViroKit.podspec').is_file())
        self.assertFalse((root / 'ios/dist/ViroKit.framework/stale.h').exists())

    def test_builds_simulator_slice_into_xcframework(self):
        root, result = self.run_build()
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = (root / 'xcodebuild.log').read_text().splitlines()
        self.assertTrue(any('-sdk iphoneos ' in c for c in calls), calls)
        simulator = [c for c in calls if '-sdk iphonesimulator ' in c]
        self.assertEqual(len(simulator), 1, calls)
        self.assertIn('ARCHS=arm64 ', simulator[0] + ' ')
        self.assertNotIn('x86_64', simulator[0])
        create = [c for c in calls if c.startswith('-create-xcframework')]
        self.assertEqual(len(create), 1, calls)
        self.assertIn('Release-iphoneos/ViroKit.framework', create[0])
        self.assertIn('Release-iphonesimulator/ViroKit.framework', create[0])

    def test_builds_the_rive_runtime_it_links(self):
        for with_rive in ('1', '0'):
            root, result = self.run_build(with_rive=with_rive)
            self.assertEqual(result.returncode, 0, result.stderr)
            builds = [c for c in (root / 'xcodebuild.log').read_text().splitlines() if '-sdk ' in c]
            self.assertEqual(len(builds), 2)
            for build in builds:
                self.assertIn(f'VIRO_WITH_RIVE={with_rive}', build.split())
            for target in ('ios-device', 'ios-simulator'):
                archive = root / 'apple/rive/out' / target / 'libviro_rive_runtime.a'
                self.assertEqual(archive.exists(), with_rive == '1')

    def test_jenkins_does_not_call_retired_lane(self):
        # Upstream 3.3.0 deleted the Jenkinsfile; with no file there is no
        # lane to call. If it comes back, it must not call the retired one.
        jenkinsfile = ROOT / 'Jenkinsfile'
        if not jenkinsfile.exists():
            return
        self.assertNotIn('fastlane virorender_viroreact_virokit_static_lib',
                         jenkinsfile.read_text())

    def test_successful_xcode_exit_without_binary_fails_packaging(self):
        _, result = self.run_build(produce_binary=False)
        self.assertNotEqual(result.returncode, 0)


if __name__ == '__main__':
    unittest.main()
