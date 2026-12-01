"""Contracts for the macOS release path."""

import json
import re
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "scripts" / "tests"))
import check_pins  # noqa: E402
from test_check_pins import ACCEPTED_VERSIONS, REJECTED_VERSIONS  # noqa: E402


class MacOSContractTests(unittest.TestCase):
    def test_ci_builds_the_locked_sdk_and_uncached_title_in_both_publish_modes(self):
        workflow = (ROOT / ".github/workflows/build.yml").read_text(encoding="ascii")
        job = workflow.split("\n  build-macos:\n", 1)[1]
        for text in (
            "runs-on: macos-15",
            "timeout-minutes: 180",
            "/Applications/Xcode_16.4.app/Contents/Developer",
            'test "$(uname -m)" = arm64',
            "brew install cmake ninja vulkan-loader molten-vk",
            "rexglue-sdk.lock.json",
            "steps.sdk-lock-macos.outputs.commit",
            "submodule update --init --recursive",
            "cmake --preset mac-arm64 -DREXGLUE_BUILD_TESTS=OFF",
            "-DCMAKE_OSX_ARCHITECTURES=arm64",
            "-DCMAKE_OSX_DEPLOYMENT_TARGET=13.3",
            "--target install --parallel 2",
            "GH_TOKEN: ${{ secrets.ASSETS_TOKEN }}",
            "GIT_CONFIG_VALUE_0: '!gh auth git-credential'",
            "--include='game/default.xex,game/default.xexp' --exclude=''",
            "if: always()",
            "EXPECTED_XEX_SIZE",
            "EXPECTED_XEXP_SIZE",
            "--before-codegen out/build/mac-arm64-release",
            "--target rerevved_codegen",
            "python scripts/audit_compile_launchers.py out/build/mac-arm64-release",
            "cmake --build --preset mac-arm64-release --parallel 2",
            "ctest --test-dir out/build/mac-arm64-release -C Release -j 2 --output-on-failure",
            "--platform macos --arch arm64",
            '--macos-root "$extract_root/$archive_name"',
            "out/rerevved-v*-macos-arm64.tar.gz\n",
            "out/rerevved-release-macos-arm64.json\n",
            "inputs.publish_mode == 'release' && 1 || 14",
        ):
            with self.subTest(text=text):
                self.assertIn(text, job)
        self.assertNotIn("actions/cache", job)
        self.assertNotIn("sccache", job)
        self.assertNotIn("if: inputs.publish_mode", job)
        release = (ROOT / ".github/workflows/release.yml").read_text(encoding="ascii")
        self.assertIn("pattern: rerevved-*", release)
        self.assertIn("artifacts/*.tar.gz", release)
        self.assertIn("artifacts/rerevved-release-*.json", release)
        self.assertLess(
            release.index("name: Check release assets"),
            release.index("name: Create release tag"),
        )
        for platform in ("windows-x64", "linux-x64", "macos-arm64"):
            self.assertIn(f"{platform}:", release)

    def test_windows_job_fetches_and_verifies_only_the_pinned_launcher(self):
        workflow = (ROOT / ".github/workflows/build.yml").read_text(encoding="ascii")
        self.assertIn("\npermissions:\n  contents: read\n", workflow)
        job = workflow.split("\n  build:\n", 1)[1].split("\n  build-linux:\n")[0]
        for text in (
            "id: launcher-lock",
            "Test-Path -LiteralPath rerevved-launcher.lock.json",
            "-cne 'https://github.com/ReRevvedRecomp/rerevved-launcher'",
            "Invalid rerevved-launcher lock version",
            "Invalid rerevved-launcher lock licenses_sha256",
            "-cnotmatch '^[0-9a-f]{64}\\z'",
            "if: steps.launcher-lock.outputs.present == 'true'",
            "LAUNCHER_VERSION: ${{ steps.launcher-lock.outputs.version }}",
            "https://github.com/ReRevvedRecomp/rerevved-launcher/releases/download/"
            "v$env:LAUNCHER_VERSION/rerevved-launcher.exe",
            "Invoke-WebRequest -Uri $uri -OutFile $path -ErrorAction Stop",
            "https://github.com/ReRevvedRecomp/rerevved-launcher/releases/download/"
            "v$env:LAUNCHER_VERSION/rerevved-launcher-licenses.txt",
            "Invoke-WebRequest -Uri $uri -OutFile $licenses -ErrorAction Stop",
            "LAUNCHER_EXE: ${{ steps.launcher.outputs.path }}",
            "LAUNCHER_LICENSES: ${{ steps.launcher.outputs.licenses }}",
            "if ($env:LAUNCHER_EXE) { $packageArgs += @('--launcher-exe', $env:LAUNCHER_EXE, "
            "'--launcher-licenses', $env:LAUNCHER_LICENSES) }",
            "python scripts/package.py @packageArgs",
        ):
            with self.subTest(text=text):
                self.assertIn(text, job)
        steps = [
            "name: Read launcher lock",
            "name: Download launcher",
            "name: Package archive",
            "name: Validate archive allowlist",
        ]
        positions = [job.index(step) for step in steps]
        self.assertEqual(positions, sorted(positions))
        self.assertEqual(workflow.count("--launcher-exe"), 1)

    def test_workflow_and_checker_accept_the_same_launcher_versions(self):
        workflow = (ROOT / ".github/workflows/build.yml").read_text(encoding="ascii")
        match = re.search(
            r"-cnotmatch '(\^[^']*)'\)\) \{ throw 'Invalid rerevved-launcher lock version'",
            workflow,
        )
        self.assertIsNotNone(match)
        # Non-string JSON values must be refused before any pattern runs.
        for field in ("repository", "version", "sha256", "licenses_sha256"):
            self.assertIn(f"($lock.{field} -isnot [string]) -or", workflow)
        # .NET and Python spell the end-of-text anchor differently.
        pattern = re.compile(match.group(1).replace("\\z", "\\Z"), re.ASCII)
        for version in ACCEPTED_VERSIONS + REJECTED_VERSIONS:
            with self.subTest(version=version):
                self.assertEqual(
                    pattern.search(version) is not None,
                    check_pins.SEMVER.fullmatch(version) is not None,
                )

    def test_presets_pin_arm64_and_the_deployment_floor(self):
        presets = json.loads((ROOT / "CMakePresets.json").read_text(encoding="ascii"))
        configure = {entry["name"]: entry for entry in presets["configurePresets"]}
        base = configure["mac-arm64-base"]
        self.assertEqual(base["condition"]["rhs"], "Darwin")
        self.assertEqual(base["cacheVariables"]["CMAKE_OSX_ARCHITECTURES"], "arm64")
        self.assertEqual(base["cacheVariables"]["CMAKE_OSX_DEPLOYMENT_TARGET"], "13.3")
        for kind in ("release", "developer"):
            name = f"mac-arm64-{kind}"
            for section in ("buildPresets", "testPresets"):
                entries = {entry["name"]: entry for entry in presets[section]}
                self.assertEqual(entries[name]["configurePreset"], name)


if __name__ == "__main__":
    unittest.main()
