"""Contracts for the macOS release path."""

import json
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "scripts" / "tests"))
import check_pins  # noqa: E402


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

    def test_release_publishes_the_version_notes(self):
        release = (ROOT / ".github/workflows/release.yml").read_text(encoding="ascii")
        for text in (
            'if [[ ! -s "docs/release-notes/$version.md" ]]; then',
            "jq -e '.notes | type == \"string\" and length > 0'",
            'gh api "repos/$GITHUB_REPOSITORY/releases/generate-notes"',
            "**Version %s Notes**",
            "jq -r .notes artifacts/rerevved-release-windows-x64.json",
            "body_path: release-body.md",
        ):
            with self.subTest(text=text):
                self.assertIn(text, release)
        self.assertNotIn("generate_release_notes", release)
        for step in ("no notes", "name: Write release notes"):
            with self.subTest(step=step):
                self.assertLess(
                    release.index(step), release.index("name: Create release tag")
                )

    def test_windows_job_fetches_and_verifies_only_the_pinned_launcher(self):
        workflow = (ROOT / ".github/workflows/build.yml").read_text(encoding="ascii")
        self.assertIn("\npermissions:\n  contents: read\n", workflow)
        job = workflow.split("\n  build:\n", 1)[1].split("\n  build-linux:\n")[0]
        for text in (
            "name: Fetch launcher",
            "id: launcher",
            "python scripts/fetch_launcher.py --platform windows",
            "LAUNCHER_EXE: ${{ steps.launcher.outputs.binary }}",
            "LAUNCHER_LICENSES: ${{ steps.launcher.outputs.licenses }}",
            "if ($env:LAUNCHER_EXE) { $packageArgs += @('--launcher-exe', $env:LAUNCHER_EXE, "
            "'--launcher-licenses', $env:LAUNCHER_LICENSES) }",
            "python scripts/package.py @packageArgs",
        ):
            with self.subTest(text=text):
                self.assertIn(text, job)
        steps = [
            "name: Fetch launcher",
            "name: Package archive",
            "name: Validate archive allowlist",
        ]
        positions = [job.index(step) for step in steps]
        self.assertEqual(positions, sorted(positions))
        self.assertEqual(workflow.count("--launcher-exe"), 1)

    def test_workflow_and_checker_accept_the_same_launcher_versions(self):
        workflow = (ROOT / ".github/workflows/build.yml").read_text(encoding="ascii")
        helper = (ROOT / "scripts/fetch_launcher.py").read_text(encoding="ascii")
        self.assertIn("read_launcher_lock", helper)
        self.assertIn("LAUNCHER_PLATFORM_HASHES", helper)
        self.assertIn("urllib.request.urlopen", helper)
        for platform in ("windows", "linux", "macos"):
            self.assertIn(
                f"fetch_launcher.py --platform {platform}",
                workflow,
            )
        self.assertEqual(
            check_pins.validate_launcher_lock(
                {
                    "repository": check_pins.LAUNCHER_REPOSITORY,
                    "version": "1.2.3",
                    "sha256": "ab" * 32,
                    "licenses_sha256": "cd" * 32,
                    "linux_sha256": "ef" * 32,
                    "macos_sha256": "12" * 32,
                }
            ),
            [],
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
