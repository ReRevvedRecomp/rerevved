"""Archive inventory checker tests."""

import hashlib
import io
import json
import os
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest import mock

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "scripts"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import package  # noqa: E402
from check_package_inventory import check, main  # noqa: E402
from package import expected_entries  # noqa: E402
from test_package import make_junction, native_pack_contents  # noqa: E402


def archive_name(platform):
    arch = "arm64" if platform == "macos" else "x64"
    return f"rerevved-v1.0.0-{platform}-{arch}" + (
        ".zip" if platform == "windows" else ".tar.gz"
    )


def write_zip(path, files, extra, directories):
    root = path.name.removesuffix(".zip")
    with zipfile.ZipFile(path, "w") as archive:
        for name in sorted(files) + list(extra):
            archive.writestr(f"{root}/{name}", "x")
        for name in ("game",) if "game" in directories else ():
            archive.writestr(f"{root}/{name}/", "")


def write_tar(path, files, extra, directories, mode=0o755, launcher_mode=0o755):
    root = path.name.removesuffix(".tar.gz")
    with tarfile.open(path, "w:gz") as archive:
        for name in [""] + sorted(directories):
            info = tarfile.TarInfo(f"{root}/{name}".rstrip("/"))
            info.type = tarfile.DIRTYPE
            archive.addfile(info)
        for name in sorted(files) + list(extra):
            info = tarfile.TarInfo(f"{root}/{name}")
            info.size = 1
            info.mode = (
                mode
                if name == "rerevved"
                else launcher_mode
                if name == "rerevved-launcher"
                else 0o644
            )
            archive.addfile(info, io.BytesIO(b"x"))


class InventoryTests(unittest.TestCase):
    pinned = False

    def setUp(self):
        # Keep every case independent of a launcher lock in the checkout.
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.lock = Path(scratch.name) / "rerevved-launcher.lock.json"
        patch = mock.patch.object(package, "LAUNCHER_LOCK", self.lock)
        patch.start()
        self.addCleanup(patch.stop)
        if self.pinned:
            self.lock.write_text(
                json.dumps(
                    {
                        "repository": "https://github.com/ReRevvedRecomp/rerevved-launcher",
                        "version": "1.2.3",
                        "sha256": "ab" * 32,
                        "licenses_sha256": "cd" * 32,
                        "linux_sha256": "ef" * 32,
                        "macos_sha256": "12" * 32,
                    }
                ),
                encoding="ascii",
            )

    def run_case(
        self,
        platform,
        drop=(),
        extra=(),
        without_directories=(),
        mode=0o755,
        launcher_mode=0o755,
        launcher=None,
    ):
        if launcher is None:
            launcher = self.pinned
        directories, files = expected_entries(platform, launcher=launcher)
        directories = directories - set(without_directories)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / archive_name(platform)
            if platform == "windows":
                write_zip(path, files - set(drop), extra, directories)
            else:
                write_tar(
                    path,
                    files - set(drop),
                    extra,
                    directories,
                    mode,
                    launcher_mode,
                )
            return check(path, platform, launcher=launcher)

    def test_exact_inventory_passes(self) -> None:
        self.assertEqual(self.run_case("windows"), [])
        self.assertEqual(self.run_case("windows", launcher=True), [])
        self.assertEqual(self.run_case("linux"), [])
        self.assertEqual(self.run_case("macos"), [])

    def test_pinned_launcher_is_expected_exactly_on_windows(self) -> None:
        directories, files = expected_entries("windows", launcher=True)
        self.assertEqual(
            files - expected_entries("windows")[1],
            {"rerevved-launcher.exe", "licenses/rerevved-launcher-licenses.txt"},
        )
        for platform in ("linux", "macos"):
            self.assertEqual(
                expected_entries(platform, launcher=True)[1]
                - expected_entries(platform)[1],
                {"rerevved-launcher", "licenses/rerevved-launcher-licenses.txt"},
            )
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / archive_name("windows")
            write_zip(path, files, (), directories)
            self.assertEqual(check(path, "windows", launcher=True), [])
            self.assertEqual(
                check(path, "windows", launcher=False),
                [
                    "unexpected file: licenses/rerevved-launcher-licenses.txt",
                    "unexpected file: rerevved-launcher.exe",
                ],
            )
            write_zip(path, files - {"rerevved-launcher.exe"}, (), directories)
            self.assertEqual(
                check(path, "windows", launcher=True),
                ["missing file: rerevved-launcher.exe"],
            )

    def test_default_follows_the_launcher_lock(self) -> None:
        self.lock.unlink(missing_ok=True)
        directories, files = expected_entries("windows", launcher=True)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / archive_name("windows")
            write_zip(path, files, (), directories)
            self.assertEqual(
                check(path, "windows"),
                [
                    "unexpected file: licenses/rerevved-launcher-licenses.txt",
                    "unexpected file: rerevved-launcher.exe",
                ],
            )
            self.lock.write_text(
                json.dumps(
                    {
                        "repository": "https://github.com/ReRevvedRecomp/rerevved-launcher",
                        "version": "1.2.3",
                        "sha256": "ab" * 32,
                        "licenses_sha256": "cd" * 32,
                    }
                ),
                encoding="ascii",
            )
            self.assertEqual(check(path, "windows"), [])
            self.assertEqual(main(["--platform", "windows", str(path)]), 0)
            write_zip(path, files - {"rerevved-launcher.exe"}, (), directories)
            self.assertEqual(main(["--platform", "windows", str(path)]), 1)

    def test_default_reports_a_malformed_platform_hash(self) -> None:
        self.lock.write_text(
            json.dumps(
                {
                    "repository": "https://github.com/ReRevvedRecomp/rerevved-launcher",
                    "version": "1.2.3",
                    "sha256": "ab" * 32,
                    "licenses_sha256": "cd" * 32,
                    "linux_sha256": "bad",
                }
            ),
            encoding="ascii",
        )
        directories, files = expected_entries("linux")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / archive_name("linux")
            write_tar(path, files, (), directories)
            self.assertEqual(
                check(path, "linux"),
                [
                    "invalid launcher lock: Launcher lock linux_sha256 is not 64 lowercase hex digits"
                ],
            )

    def test_windows_only_files_are_not_expected_on_linux(self) -> None:
        self.assertEqual(
            self.run_case("linux", extra=["rexglue.exe"]),
            ["unexpected file: rexglue.exe"],
        )

    def test_missing_binary_is_reported(self) -> None:
        self.assertEqual(
            self.run_case("windows", drop=["rexruntime.dll"]),
            ["missing file: rexruntime.dll"],
        )

    def test_forbidden_and_unlisted_files_are_reported(self) -> None:
        problems = self.run_case("windows", extra=["game/default.xex"])
        self.assertIn("forbidden suffix: game/default.xex", problems)
        self.assertIn("unexpected file: game/default.xex", problems)

    def test_missing_game_directory_is_reported(self) -> None:
        for platform in ("windows", "linux", "macos"):
            self.assertEqual(
                self.run_case(platform, without_directories=["game"]),
                ["missing directory: game"],
            )

    def test_linux_executable_bit_is_required(self) -> None:
        self.assertEqual(
            self.run_case("linux", mode=0o644), ["rerevved has no executable mode bit"]
        )
        self.assertEqual(
            self.run_case("linux", launcher=True, launcher_mode=0o644),
            ["rerevved-launcher has no executable mode bit"],
        )

    def test_macos_runtime_files_and_executable_mode_are_required(self) -> None:
        for filename in (
            "librexgpu-xenos.dylib",
            "libTracyClient.dylib",
            "vulkan/lib/libvulkan.1.dylib",
            "vulkan/lib/libMoltenVK.dylib",
            "vulkan/share/vulkan/icd.d/MoltenVK_icd.json",
            "licenses/MOLTENVK-LICENSE.txt",
        ):
            with self.subTest(filename=filename):
                self.assertEqual(
                    self.run_case("macos", drop=[filename]),
                    [f"missing file: {filename}"],
                )
        self.assertEqual(
            self.run_case("macos", mode=0o644), ["rerevved has no executable mode bit"]
        )

    def test_macos_archive_rejects_x64_name(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "rerevved-v1.0.0-macos-x64.tar.gz"
            directories, files = expected_entries("macos")
            write_tar(path, files, (), directories)
            self.assertIn(f"unexpected archive name: {path.name}", check(path, "macos"))

    def test_tar_link_entries_are_reported(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / archive_name("linux")
            root = path.name.removesuffix(".tar.gz")
            with tarfile.open(path, "w:gz") as archive:
                link = tarfile.TarInfo(f"{root}/rerevved")
                link.type = tarfile.SYMTYPE
                link.linkname = "/etc/passwd"
                archive.addfile(link)
            problems = check(path, "linux")
        self.assertIn(f"link or special entry: {root}/rerevved", problems)

    def test_zip_symlink_entry_is_reported(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / archive_name("windows")
            root = path.name.removesuffix(".zip")
            with zipfile.ZipFile(path, "w") as archive:
                info = zipfile.ZipInfo(f"{root}/rerevved.exe")
                info.external_attr = 0o120777 << 16
                archive.writestr(info, "/etc/passwd")
            problems = check(path, "windows")
        self.assertIn(f"link or special entry: {root}/rerevved.exe", problems)

    def test_tar_root_entry_is_required(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / archive_name("linux")
            root = path.name.removesuffix(".tar.gz")
            with tarfile.open(path, "w:gz") as archive:
                info = tarfile.TarInfo(f"{root}/game")
                info.type = tarfile.DIRTYPE
                archive.addfile(info)
            self.assertIn(f"missing root directory entry: {root}", check(path, "linux"))

    def test_regular_file_named_like_a_directory_is_reported(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / archive_name("linux")
            root = path.name.removesuffix(".tar.gz")
            with tarfile.open(path, "w:gz") as archive:
                info = tarfile.TarInfo(f"{root}/game/")
                info.size = 1
                archive.addfile(info, io.BytesIO(b"x"))
            problems = check(path, "linux")
        self.assertIn("unexpected file: game", problems)
        self.assertIn("missing directory: game", problems)

    def test_noncanonical_entry_name_is_reported(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / archive_name("windows")
            root = path.name.removesuffix(".zip")
            with zipfile.ZipFile(path, "w") as archive:
                archive.writestr(f"{root}/LICENSE.txt", "x")
                archive.writestr(f"{root}//LICENSE.txt", "x")
            problems = check(path, "windows")
        self.assertIn(f"unsafe entry name: {root}//LICENSE.txt", problems)

    def test_zip_directory_trickery_is_reported(self) -> None:
        cases = {
            "symlinked directory": (
                "{root}/game/",
                0o120777 << 16,
                "link or special entry",
            ),
            "double slash": ("{root}/game//", 0o40755 << 16, "unsafe entry name"),
            "root as file": ("{root}", 0o100644 << 16, "root entry is not a directory"),
        }
        for label, (template, attr, expected) in cases.items():
            with self.subTest(label), tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / archive_name("windows")
                root = path.name.removesuffix(".zip")
                with zipfile.ZipFile(path, "w") as archive:
                    info = zipfile.ZipInfo(template.format(root=root))
                    info.external_attr = attr
                    archive.writestr(info, "")
                    archive.writestr(f"{root}/LICENSE.txt", "x")
                problems = check(path, "windows")
                self.assertTrue(any(p.startswith(expected) for p in problems), problems)

    def test_extension_must_match_platform(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            name = "rerevved-v1.0.0-windows-x64.tar.gz"
            path = Path(directory) / name
            write_tar(path, {"rerevved.exe"}, (), {"game"})
            self.assertIn(f"unexpected archive name: {name}", check(path, "windows"))

    def test_wrong_archive_name_is_reported(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "other.zip"
            write_zip(path, {"rerevved.exe"}, (), {"game"})
            self.assertIn("unexpected archive name: other.zip", check(path, "windows"))

    def test_duplicate_entry_is_reported(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / archive_name("windows")
            root = path.stem
            with zipfile.ZipFile(path, "w") as archive:
                archive.writestr(f"{root}/LICENSE.txt", "x")
                with self.assertWarnsRegex(UserWarning, "Duplicate name"):
                    archive.writestr(f"{root}/LICENSE.txt", "x")
            self.assertIn(
                f"duplicate entry: {root}/LICENSE.txt", check(path, "windows")
            )

    def test_wrong_root_is_reported(self) -> None:
        for roots in (("other",), ("{root}", "other")):
            with self.subTest(roots=roots), tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / archive_name("windows")
                names = sorted(name.format(root=path.stem) for name in roots)
                with zipfile.ZipFile(path, "w") as archive:
                    for name in names:
                        archive.writestr(f"{name}/LICENSE.txt", "x")
                self.assertEqual(
                    check(path, "windows"),
                    [f"archive must have the single root {path.stem}, found {names}"],
                )


class PinnedInventoryTests(InventoryTests):
    """Run every case again with a launcher lock present."""

    pinned = True


PACK = "native-shaders/"
# The command line runs out of process, against the checkout's launcher lock.
CLI_LAUNCHER = (REPO / "rerevved-launcher.lock.json").is_file()


class NativeInventoryTests(unittest.TestCase):
    def setUp(self):
        # Keep every case independent of a launcher lock in the checkout.
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        patch = mock.patch.object(
            package, "LAUNCHER_LOCK", Path(scratch.name) / "rerevved-launcher.lock.json"
        )
        patch.start()
        self.addCleanup(patch.stop)

    def build(
        self,
        directory,
        drop=(),
        extra=(),
        replace=None,
        as_directory=False,
        launcher=False,
    ):
        """Write a native zip (or its extraction) and return its path."""
        _, files = expected_entries("windows", "native", launcher)
        contents = {PACK + k: v for k, v in native_pack_contents().items()}
        contents.update({PACK + k: v for k, v in (replace or {}).items()})
        for name in drop:
            contents.pop(name, None)
        files = {n for n in files if n not in set(drop) and n not in contents}
        name = "rerevved-v1.0.0-windows-x64-native"
        path = Path(directory) / (name + ".zip")
        with zipfile.ZipFile(path, "w") as archive:
            for member in sorted(files):
                archive.writestr(f"{name}/{member}", "x")
            for member, data in sorted(contents.items()):
                archive.writestr(f"{name}/{member}", data)
            for member in extra:
                archive.writestr(f"{name}/{member}", "x")
            archive.writestr(f"{name}/game/", "")
        if as_directory:
            with zipfile.ZipFile(path) as archive:
                archive.extractall(directory)
            return Path(directory) / name
        return path

    def run_native(self, as_directory=False, **kwargs):
        with tempfile.TemporaryDirectory() as directory:
            path = self.build(directory, as_directory=as_directory, **kwargs)
            return check(path, "windows", "native")

    def test_native_inventory_is_default_minus_plugin_plus_pack_manifest(self) -> None:
        default_dirs, default = expected_entries("windows")
        native_dirs, native = expected_entries("windows", "native")
        self.assertEqual(default - native, {"rexgpu-xenos.dll"})
        self.assertEqual(native - default, {"native-shaders/pack.toml"})
        self.assertEqual(native_dirs - default_dirs, {"native-shaders"})
        self.assertEqual(default_dirs - native_dirs, set())
        self.assertIn("rexruntime.dll", native)

    def test_default_inventory_still_requires_each_platforms_plugin(self) -> None:
        for platform, plugin in (
            ("windows", "rexgpu-xenos.dll"),
            ("linux", "librexgpu-xenos.so"),
            ("macos", "librexgpu-xenos.dylib"),
        ):
            self.assertEqual(
                InventoryTests().run_case(platform, drop=[plugin]),
                [f"missing file: {plugin}"],
            )

    def test_native_archive_and_directory_with_pack_pass(self) -> None:
        self.assertEqual(self.run_native(), [])
        self.assertEqual(self.run_native(as_directory=True), [])

    def test_native_pack_manifest_is_required(self) -> None:
        self.assertEqual(
            self.run_native(drop=["native-shaders/pack.toml"]),
            ["missing file: native-shaders/pack.toml"],
        )

    def test_plugin_in_native_package_is_an_error(self) -> None:
        names = (
            "rexgpu-xenos.dll",
            "librexgpu-xenos.so",
            "librexgpu-xenos.dylib",
            "REXGPU-XENOS.DLL",
            "RexGpu-Xenos.Dll",
            "rexgpu-xenos.dll.",
            "rexgpu-xenos.dll ",
            "rexgpu-xenos.dll:stream",
            "bin/rexgpu-xenos.dll",
            "native-shaders/rexgpu-xenos.dll",
            "native-shaders/stages/x/REXGPU-XENOS.DLL",
        )
        for name in names:
            for as_directory in (False, True):
                if as_directory and (name.endswith((".", " ")) or ":" in name):
                    continue  # Windows cannot create these on disk
                with self.subTest(name=name, directory=as_directory):
                    problems = self.run_native(extra=[name], as_directory=as_directory)
                    self.assertEqual(
                        [p for p in problems if p.startswith("xenos")],
                        [f"xenos plugin in native package: {name}"],
                    )
                    # A directory scan also lists the stray parent directory.
                    self.assertLessEqual(
                        {p for p in problems if not p.startswith("xenos")},
                        {"unexpected directory: bin"},
                    )

    def test_native_pack_rejects_files_the_loader_does_not_read(self) -> None:
        digest = "ab" * 32
        for name in (
            "native-shaders/readme.txt",
            "native-shaders/objects/notadigest.dxil",
            f"native-shaders/objects/{digest}.dll",
            "native-shaders/stages/stage.toml",
            "native-shaders/stages/x/y/stage.toml",
            "native-shaders/stages./family.toml",
            "native-shaders/stages/stage-1./stage.toml",
            "native-shaders/con/family.toml",
            "native-shaders/../pack.toml",
            "outside/pack.toml",
        ):
            with self.subTest(name=name):
                problems = self.run_native(extra=[name])
                self.assertTrue(
                    any(
                        p.startswith(("unexpected file", "unsafe entry"))
                        for p in problems
                    ),
                    problems,
                )

    def test_native_pack_rejects_injected_original_microcode(self) -> None:
        for as_directory in (False, True):
            with self.subTest(directory=as_directory):
                problems = self.run_native(
                    extra=[f"native-shaders/objects/{'ab' * 32}.ucode.be.bin"],
                    as_directory=as_directory,
                )
                self.assertEqual(
                    problems,
                    [
                        "unexpected file: "
                        f"native-shaders/objects/{'ab' * 32}.ucode.be.bin"
                    ],
                )

    def test_native_pack_object_signatures_are_required(self) -> None:
        for extension, label, invalid in (
            ("dxil", "DXIL", b"not dxil"),
            ("spv", "SPIR-V", b"not spirv"),
        ):
            with self.subTest(extension=extension):
                original = next(
                    name
                    for name in native_pack_contents()
                    if name.endswith(f".{extension}")
                )
                replacement = (
                    f"objects/{hashlib.sha256(invalid).hexdigest()}.{extension}"
                )
                problems = self.run_native(
                    drop=[PACK + original], replace={replacement: invalid}
                )
                self.assertEqual(
                    problems,
                    [
                        f"native-shaders: object has invalid {label} signature: {replacement}"
                    ],
                )

    def test_object_bytes_must_match_their_name(self) -> None:
        name = next(n for n in native_pack_contents() if n.endswith(".dxil"))
        for as_directory in (False, True):
            self.assertEqual(
                self.run_native(replace={name: b"other"}, as_directory=as_directory),
                [f"native-shaders: object does not match its SHA-256: {name}"],
            )

    def test_pack_manifests_reject_binary_and_lfs_content(self) -> None:
        lfs = (
            b"version https://git-lfs.github.com/spec/v1\n"
            b"oid sha256:" + b"0" * 64 + b"\nsize 12\n"
        )
        for name in (
            "pack.toml",
            "stages/stage-1/stage.toml",
            "scene/family.toml",
        ):
            for data, reason in (
                (b"\0" * 12, "invalid TOML"),
                (lfs, "Git LFS pointer"),
            ):
                with self.subTest(name=name, reason=reason):
                    expected = f"native-shaders: {reason}: {name}"
                    self.assertEqual(self.run_native(replace={name: data}), [expected])
            for data in ("# caf\u00e9\nx = 1\n".encode("utf-8"), b"x = 1\n"):
                with self.subTest(name=name, data=data):
                    self.assertEqual(self.run_native(replace={name: data}), [])

    def test_family_named_like_a_pack_directory_is_a_family_path(self) -> None:
        for name in ("objects/family.toml", "stages/family.toml"):
            self.assertEqual(
                self.run_native(replace={name: b"x = 1\n"}),
                [],
            )

    def test_empty_pack_files_are_rejected(self) -> None:
        self.assertEqual(
            self.run_native(replace={"scene/family.toml": b""}),
            ["native-shaders: empty file: scene/family.toml"],
        )

    def test_pack_size_bounds_are_enforced(self) -> None:
        self.assertEqual(
            self.run_native(replace={"scene/family.toml": b"#" * (1024 * 1024 + 1)}),
            ["native-shaders: over the size bound: scene/family.toml"],
        )

    def test_extracted_directory_links_are_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = self.build(directory, as_directory=True)
            outside = Path(directory) / "outside"
            outside.mkdir()
            make_junction(root / "native-shaders" / "linked", outside)
            self.assertEqual(
                check(root, "windows", "native"),
                ["link or special entry: " + f"{root.name}/native-shaders/linked"],
            )
        with tempfile.TemporaryDirectory() as directory:
            real = self.build(directory, as_directory=True)
            link = Path(directory) / "rerevved-v1.0.0-windows-x64-native-link"
            make_junction(link, real)
            self.assertEqual(
                check(link, "windows", "native"), [f"root is a link: {link.name}"]
            )

    def test_dangling_symlink_is_reported_not_raised(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = self.build(directory, as_directory=True)
            try:
                os.symlink(Path(directory) / "missing", root / "dangling")
            except (OSError, NotImplementedError):
                self.skipTest("cannot create a symlink")
            self.assertEqual(
                check(root, "windows", "native"),
                [f"link or special entry: {root.name}/dangling"],
            )

    def test_directory_given_as_dot_or_with_trailing_separator(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = self.build(directory, as_directory=True, launcher=CLI_LAUNCHER)
            cli = str(REPO / "scripts" / "check_package_inventory.py")
            for argument in (".", str(root) + os.sep):
                result = subprocess.run(
                    [
                        sys.executable,
                        cli,
                        "--platform",
                        "windows",
                        "--variant",
                        "native",
                        argument,
                    ],
                    cwd=root,
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.strip(), f"inventory: ok {root.name}")

    def test_dangling_root_link_is_a_clean_error(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / "gone"
            target.mkdir()
            link = Path(directory) / "rerevved-v1.0.0-windows-x64-native"
            make_junction(link, target)
            target.rmdir()
            self.assertEqual(
                check(link, "windows", "native"), [f"root is a link: {link.name}"]
            )
            result = subprocess.run(
                [
                    sys.executable,
                    str(REPO / "scripts" / "check_package_inventory.py"),
                    "--platform",
                    "windows",
                    "--variant",
                    "native",
                    str(link),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(result.returncode, 1)
            self.assertIn(f"error: root is a link: {link.name}", result.stderr)
            self.assertNotIn("Traceback", result.stderr)

    def test_default_variant_does_not_accept_directories(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = self.build(directory, as_directory=True)
            with self.assertRaises(OSError):
                check(root, "windows")
            result = subprocess.run(
                [
                    sys.executable,
                    str(REPO / "scripts" / "check_package_inventory.py"),
                    "--platform",
                    "windows",
                    str(root),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(result.returncode, 1)
            self.assertNotIn("inventory: ok", result.stdout)

    def test_default_archive_cli_is_unchanged(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "rerevved-v1.0.0-windows-x64.zip"
            directories, files = expected_entries("windows", launcher=CLI_LAUNCHER)
            write_zip(path, files, (), directories)
            run = lambda *args: subprocess.run(  # noqa: E731
                [
                    sys.executable,
                    str(REPO / "scripts" / "check_package_inventory.py"),
                    *args,
                ],
                capture_output=True,
                text=True,
            )
            result = run("--platform", "windows", str(path))
            self.assertEqual(
                (result.returncode, result.stdout.strip()),
                (0, "inventory: ok rerevved-v1.0.0-windows-x64.zip"),
            )
            result = run("--platform", "linux", str(path))
            self.assertEqual(result.returncode, 1)
            self.assertIn(
                "error: unexpected archive name: rerevved-v1.0.0-windows-x64.zip",
                result.stderr,
            )

    def test_combined_inventory_needs_both_the_pack_and_xenos(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / archive_name("windows")
            directories, files = expected_entries("windows")
            write_zip(path, files, (), directories)
            self.assertIn(
                "missing file: native-shaders/pack.toml",
                check(path, "windows", native_pack=True),
            )
            directories, files = expected_entries("windows", "native")
            write_zip(path, files, (), directories)
            self.assertIn(
                "missing file: rexgpu-xenos.dll",
                check(path, "windows", native_pack=True),
            )

    def test_default_archive_rejects_native_pack_and_name(self) -> None:
        self.assertEqual(
            InventoryTests().run_case("windows", extra=["native-shaders/pack.toml"]),
            ["unexpected file: native-shaders/pack.toml"],
        )

    def test_native_name_and_platform_are_enforced(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / archive_name("windows")
            directories, files = expected_entries("windows", "native")
            write_zip(path, files, (), directories)
            self.assertIn(
                f"unexpected archive name: {path.name}",
                check(path, "windows", "native"),
            )
        self.assertEqual(
            check(Path("rerevved-v1.0.0-linux-x64.tar.gz"), "linux", "native"),
            ["the native variant does not support linux"],
        )
        with self.assertRaises(ValueError):
            expected_entries("macos", "native")


if __name__ == "__main__":
    unittest.main()
