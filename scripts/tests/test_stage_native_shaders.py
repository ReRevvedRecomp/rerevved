"""Synthetic tests for translated-only native shader staging."""

from __future__ import annotations

import hashlib
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
import stage_native_shaders as stage  # noqa: E402


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class StageNativeShadersTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name).resolve()
        self.source = self.root / "source"
        self.destination = self.root / "destination"
        self.source.mkdir()
        self.dxil = b"DXBC translated dxil"
        self.spv = b"\x03\x02\x23\x07 translated spirv"
        self.unreferenced = b"unreferenced translated object"
        self.original = b"original microcode"
        dxil_digest = digest(self.dxil)
        spv_digest = digest(self.spv)
        unreferenced_digest = digest(self.unreferenced)
        self.source.joinpath("pack.toml").write_bytes(
            b'schema_version = 1\nstages = ["vs-main"]\nfamilies = ["scene"]\n'
        )
        self.source.joinpath("stages", "vs-main").mkdir(parents=True)
        self.source.joinpath("stages", "vs-main", "stage.toml").write_bytes(
            (
                'schema_version = 1\nid = "vs-main"\nstage = "vs"\n'
                f'word_sha256 = "{"a" * 64}"\n'
                f'code_sha256 = "{"b" * 64}"\n'
                f'container_sha256 = "{"c" * 64}"\n'
                f'translation_sha256 = "{"d" * 64}"\n\n'
                "[[variants]]\n"
                f'dxil = "{dxil_digest}"\n'
                f'spirv = "{spv_digest}"\n'
            ).encode("ascii")
        )
        self.source.joinpath("scene").mkdir()
        self.source.joinpath("scene", "family.toml").write_bytes(
            b'schema_version = 1\nfamily = "scene"\ncontract = "scene.v1"\n'
            b'stages = ["vs-main"]\n'
        )
        objects = self.source / "objects"
        objects.mkdir()
        objects.joinpath(f"{dxil_digest}.dxil").write_bytes(self.dxil)
        objects.joinpath(f"{spv_digest}.spv").write_bytes(self.spv)
        objects.joinpath(f"{unreferenced_digest}.dxil").write_bytes(self.unreferenced)
        objects.joinpath(f"{'e' * 64}.ucode.be.bin").write_bytes(self.original)
        self.source.joinpath("admission.result.toml").write_bytes(b"receipt")
        self.source.joinpath("generation.json").write_bytes(b"receipt")

    def tearDown(self) -> None:
        self.temp.cleanup()

    def test_stages_only_listed_manifests_and_referenced_translations(self) -> None:
        staged = stage.stage_native_shaders(self.source, self.destination)

        expected = {
            "pack.toml",
            "stages/vs-main/stage.toml",
            "scene/family.toml",
            f"objects/{digest(self.dxil)}.dxil",
            f"objects/{digest(self.spv)}.spv",
        }
        actual = {
            path.relative_to(self.destination).as_posix()
            for path in self.destination.rglob("*")
            if path.is_file()
        }
        self.assertEqual(actual, expected)
        self.assertEqual(
            {path.relative_to(self.destination).as_posix() for path in staged}, expected
        )
        self.assertEqual(
            (self.destination / "pack.toml").read_bytes(),
            (self.source / "pack.toml").read_bytes(),
        )
        self.assertEqual(
            (self.destination / "stages/vs-main/stage.toml").read_bytes(),
            (self.source / "stages/vs-main/stage.toml").read_bytes(),
        )

    def test_cli_validates_a_clean_output_with_package_checker(self) -> None:
        result = subprocess.run(
            [
                sys.executable,
                str(ROOT / "stage_native_shaders.py"),
                self.source,
                self.destination,
            ],
            check=False,
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_existing_stale_files_are_retained_and_identical_files_are_not_replaced(
        self,
    ) -> None:
        stale = self.destination / "objects" / "old.ucode.be.bin"
        stale.parent.mkdir(parents=True)
        stale.write_bytes(self.original)
        with self.assertRaisesRegex(ValueError, "existing files outside"):
            stage.stage_native_shaders(self.source, self.destination)
        result = subprocess.run(
            [
                sys.executable,
                str(ROOT / "stage_native_shaders.py"),
                self.source,
                self.destination,
                "--allow-existing",
            ],
            check=False,
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(stale.read_bytes(), self.original)
        before = (
            self.destination / "objects" / f"{digest(self.dxil)}.dxil"
        ).read_bytes()
        stage.stage_native_shaders(self.source, self.destination, allow_existing=True)
        self.assertEqual(
            (self.destination / "objects" / f"{digest(self.dxil)}.dxil").read_bytes(),
            before,
        )

    def test_pointer_cannot_poison_a_rebuild_before_lfs_pull(self) -> None:
        target = self.source / "objects" / f"{digest(self.dxil)}.dxil"
        target.write_bytes(b"version https://git-lfs.github.com/spec/v1\n")
        stale = self.destination / "receipt"
        stale.parent.mkdir()
        stale.write_bytes(b"offline")
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            stage.stage_native_shaders(
                self.source, self.destination, allow_existing=True
            )
        self.assertEqual(list(self.destination.iterdir()), [stale])
        target.write_bytes(self.dxil)
        stage.stage_native_shaders(self.source, self.destination, allow_existing=True)

    def test_each_variant_requires_a_supported_artifact(self) -> None:
        manifest = self.source / "stages/vs-main/stage.toml"
        with manifest.open("a", encoding="ascii") as stream:
            stream.write(f'\n[[variants]]\nspv = "{digest(self.spv)}"\n')
        with self.assertRaisesRegex(ValueError, "no translated object"):
            stage.stage_native_shaders(self.source, self.destination)
        self.assertFalse(self.destination.exists())

    def test_different_existing_file_is_not_overwritten(self) -> None:
        target = self.destination / "objects" / f"{digest(self.dxil)}.dxil"
        target.parent.mkdir(parents=True)
        target.write_bytes(b"different bytes")
        with self.assertRaisesRegex(ValueError, "refusing to overwrite different file"):
            stage.stage_native_shaders(self.source, self.destination)
        self.assertEqual(target.read_bytes(), b"different bytes")
        self.assertEqual(list(self.destination.iterdir()), [target.parent])
        self.assertEqual(list(target.parent.iterdir()), [target])


if __name__ == "__main__":
    unittest.main()
