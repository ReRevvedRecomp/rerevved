"""Release archive inventory checks."""

import contextlib
import hashlib
import io
import itertools
import json
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "scripts"))
import package  # noqa: E402
from check_package_inventory import check  # noqa: E402
from package import (  # noqa: E402
    BUNDLED_MAPS,
    BUNDLED_MODS,
    KEYBOARD_ICON_DIR,
    KEYBOARD_ICON_FILES,
    MODS_WITH_ASSETS,
    reject_developer_build,
)

MOD_NAMES = {
    f"mods/{package_id}/{name}"
    for package_id in BUNDLED_MODS
    for name in package.mod_files(package_id)
}
MAP_NAMES = {
    f"maps/{map_id}/{name}"
    for map_id in BUNDLED_MAPS
    for name in ("asset-pack.toml", "assets/map-pack/dlc.fpk")
}
NORMAL_FILES = (
    {
        "rerevved.exe",
        "rexglue.exe",
        "rexruntime.dll",
        "rexgpu-xenos.dll",
        "README.txt",
        "ONLINE.txt",
        "host-online.cmd",
        "host-online.ps1",
        "host-manual.cmd",
        "LICENSE.txt",
        "licenses/REXGLUE-LICENSE.txt",
        "game/",
        "asset-overrides/default_asset_order.txt",
        "asset-overrides/rerevved-logo/asset-pack.toml",
        "asset-overrides/rerevved-logo/assets/file-data/GFX_MainMenu_logo.dds",
        "licenses/xelu-prompts-Readme.txt",
        "licenses/xelu-prompts-PROVENANCE.md",
        "gamecontrollerdb.txt",
        "licenses/sdl-gamecontrollerdb-LICENSE",
        "dlc/README.txt",
        "rerevved-release.json",
        "recomplauncher.json",
    }
    | MOD_NAMES
    | MAP_NAMES
    | {f"{KEYBOARD_ICON_DIR}/{name}" for name in KEYBOARD_ICON_FILES}
)


def write_mods(root, kind="lua"):
    """Write the bundled Lua packages as scripts/assemble_mods.py produces them."""
    for package_id in BUNDLED_MODS:
        folder = root / package_id
        folder.mkdir(parents=True)
        entry = "rules.lua" if package_id == "canada" else "main.lua"
        content = ""
        if package_id == "canada":
            content = (
                '[content]\nkind = "civilization"\ndefinition = "civilization.toml"\n'
            )
            for name in package.mod_files(package_id):
                path = folder / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b"fixture")
        (folder / "mod.toml").write_text(
            "manifest_version = 2\n\n[mod]\n"
            f'id = "{package_id}"\nname = "{package_id}"\nversion = "1.0"\n\n'
            f'[payload]\nkind = "{kind}"\nentry = "{entry}"\n'
            'api = "rerevved.rules"\napi_version = 1\n' + content,
            encoding="ascii",
        )
        (folder / entry).write_text("return {}\n", encoding="ascii")
        if package_id in MODS_WITH_ASSETS:
            (folder / "content").mkdir()
            (folder / "content" / "dlc.fpk").write_bytes(b"fpk")
    return root


def write_maps(root):
    """Write the bundled map packs as scripts/assemble_mods.py produces them."""
    for map_id in BUNDLED_MAPS:
        archive = root / map_id / "assets" / "map-pack"
        archive.mkdir(parents=True)
        (root / map_id / "asset-pack.toml").write_text(
            f'id = "{map_id}"\n', encoding="ascii"
        )
        (archive / "dlc.fpk").write_bytes(b"fpk")
    return root


def read_archive(test, archive_path, root):
    """Return the regular members of an archive, rejecting stray or repeated names."""
    if archive_path.suffix == ".zip":
        with zipfile.ZipFile(archive_path) as archive:
            infos = archive.infolist()
            names = [info.filename for info in infos]
            for info in infos:
                kind = stat.S_IFMT(info.external_attr >> 16)
                expected = stat.S_IFDIR if info.is_dir() else stat.S_IFREG
                test.assertIn(kind, (0, expected), info.filename)
            members = {
                info.filename: archive.read(info) for info in infos if not info.is_dir()
            }
    else:
        with tarfile.open(archive_path) as archive:
            infos = archive.getmembers()
            names = [info.name for info in infos]
            for info in infos:
                test.assertTrue(info.isfile() or info.isdir(), info.name)
            members = {
                info.name: archive.extractfile(info).read()
                for info in infos
                if info.isfile()
            }
    names = [name.removesuffix("/") for name in names]
    test.assertEqual(len(names), len(set(names)), "duplicate archive member")
    for name in names:
        parts = name.split("/")
        test.assertEqual(parts[0], root, name)
        for part in parts:
            test.assertNotIn(part, ("", ".", ".."), name)
            test.assertNotIn("\\", part, name)
    return {name.removeprefix(root + "/"): data for name, data in members.items()}


def check_release_manifests(test, archive_path, asset_path, platform):
    """Check the embedded and asset manifests against the written archive."""
    for suffix in (".zip", ".tar.gz"):
        if archive_path.name.endswith(suffix):
            root = archive_path.name.removesuffix(suffix)
    version = package.read_version()
    members = read_archive(test, archive_path, root)
    text = members["rerevved-release.json"].decode("ascii")
    test.assertTrue(text.endswith("}\n"))
    manifest = json.loads(text)
    test.assertEqual(list(manifest), ["schema", "version", "platform", "files"])
    test.assertEqual(manifest["schema"], 1)
    test.assertEqual(manifest["version"], version)
    test.assertEqual(manifest["platform"], platform)
    test.assertEqual(root, f"rerevved-v{version}-{platform}")
    listed = {entry["path"]: entry for entry in manifest["files"]}
    test.assertEqual(set(listed), set(members) - {"rerevved-release.json"})
    test.assertEqual([e["path"] for e in manifest["files"]], sorted(listed))
    for path, entry in listed.items():
        test.assertEqual(entry["size"], len(members[path]), path)
        test.assertEqual(entry["sha256"], hashlib.sha256(members[path]).hexdigest())

    asset = json.loads(asset_path.read_text(encoding="ascii"))
    test.assertEqual(
        list(asset),
        ["schema", "version", "platform", "archive", "root", "notes_url", "files"],
    )
    for key in ("schema", "version", "platform", "files"):
        test.assertEqual(asset[key], manifest[key])
    archive_bytes = archive_path.read_bytes()
    test.assertEqual(
        asset["archive"],
        {
            "name": archive_path.name,
            "size": len(archive_bytes),
            "sha256": hashlib.sha256(archive_bytes).hexdigest(),
        },
    )
    test.assertEqual(asset["root"], root)
    test.assertEqual(
        asset["notes_url"],
        f"https://github.com/ReRevvedRecomp/rerevved/releases/tag/v{version}",
    )
    return members


class PackageTests(unittest.TestCase):
    def test_windows_archive_includes_default_logo_pack(self) -> None:
        for pinned in (False, True):
            with (
                self.subTest(pinned=pinned),
                tempfile.TemporaryDirectory() as directory,
            ):
                self.check_logo_pack(Path(directory), pinned)

    def check_logo_pack(self, root, pinned):
        build = root / "build"
        output = root / "output"
        build.mkdir()
        for binary in (
            "rerevved.exe",
            "rexglue.exe",
            "rexruntime.dll",
            "rexgpu-xenos.dll",
        ):
            (build / binary).write_bytes(binary.encode("ascii"))

        lock, extra, shipped = self.launcher_args(root, pinned)
        result = self.run_package(build, output, *extra, lock=lock)
        self.assertEqual(result.returncode, 0, result.stderr)

        archive_path = next(output.glob("rerevved-v*-windows-x64.zip"))
        archive_root = archive_path.stem
        self.assertEqual(check(archive_path, "windows", launcher=pinned), [])
        prefix = f"{archive_root}/asset-overrides/"
        with zipfile.ZipFile(archive_path) as archive:
            names = set(archive.namelist())
            self.assertEqual(
                names, {f"{archive_root}/{name}" for name in NORMAL_FILES | shipped}
            )
            self.assertEqual(
                archive.read(prefix + "default_asset_order.txt")
                .decode("ascii")
                .strip(),
                "rerevved-logo",
            )
        keyboard = f"{archive_root}/{KEYBOARD_ICON_DIR}/"
        self.assertEqual(
            {n for n in names if n.startswith(keyboard)},
            {keyboard + name for name in KEYBOARD_ICON_FILES},
        )
        with zipfile.ZipFile(archive_path) as archive:
            self.assertEqual(
                archive.read(keyboard + "Semicolon.dds"),
                (REPO / "assets" / KEYBOARD_ICON_DIR / "Semicolon.dds").read_bytes(),
            )
            self.assertIn(
                b"CC0",
                archive.read(f"{archive_root}/licenses/xelu-prompts-Readme.txt"),
            )
            self.assertEqual(
                archive.read(f"{archive_root}/gamecontrollerdb.txt"),
                (
                    REPO
                    / "thirdparty"
                    / "sdl-gamecontrollerdb"
                    / "gamecontrollerdb.txt"
                ).read_bytes(),
            )
        self.assertIn(prefix + "rerevved-logo/asset-pack.toml", names)
        self.assertIn(
            prefix + "rerevved-logo/assets/file-data/GFX_MainMenu_logo.dds",
            names,
        )

    def launcher_args(self, root, pinned):
        """Return the lock, extra arguments and shipped files for a launcher state."""
        if not pinned:
            return None, [], set()
        _, lock = self.launcher_lock(root)
        shipped = {name for name, _ in package.LAUNCHER_FILES}
        return lock, self.launcher_options(root), shipped

    def run_package(
        self,
        build,
        output,
        *extra,
        mods=None,
        maps=None,
        platform="windows",
        lock=None,
        notes=None,
    ):
        """Run package.main in process; lock is the launcher lock content or None."""
        if mods is None:
            mods = output.parent / "bundled-mods"
            if not mods.exists():
                write_mods(mods)
        if maps is None:
            maps = output.parent / "bundled-maps"
            if not maps.exists():
                write_maps(maps)
        lock_path = output.parent / "lock" / "rerevved-launcher.lock.json"
        if lock is not None:
            lock_path.parent.mkdir(exist_ok=True)
            lock_path.write_text(json.dumps(lock), encoding="ascii")
        argv = [
            "package.py",
            "--platform",
            platform,
            "--build-dir",
            str(build),
            "--out-dir",
            str(output),
            "--mods-dir",
            str(mods),
            "--maps-dir",
            str(maps),
            *extra,
        ]
        notes_dir = output.parent / "release-notes"
        if notes is not None:
            notes_dir.mkdir(exist_ok=True)
            (notes_dir / f"{package.read_version()}.md").write_bytes(notes)
        out, err = io.StringIO(), io.StringIO()
        with (
            mock.patch.object(package, "LAUNCHER_LOCK", lock_path),
            mock.patch.object(package, "RELEASE_NOTES", notes_dir),
            mock.patch.object(sys, "argv", argv),
            contextlib.redirect_stdout(out),
            contextlib.redirect_stderr(err),
        ):
            try:
                package.main()
                code = 0
            except SystemExit as stop:
                code = stop.code
                if isinstance(code, str):
                    err.write(code)
                    code = 1
        return SimpleNamespace(
            returncode=code, stdout=out.getvalue(), stderr=err.getvalue()
        )

    def test_windows_server_cli_sources(self):
        for location, pinned in itertools.product(
            ("build", "cache", "override"), (False, True)
        ):
            with (
                self.subTest(location=location, pinned=pinned),
                tempfile.TemporaryDirectory() as directory,
            ):
                root = Path(directory)
                build = root / "build"
                output = root / "output"
                sdk = root / "SDK with spaces"
                build.mkdir()
                (sdk / "bin").mkdir(parents=True)
                config = sdk / "lib/cmake/rexglue"
                config.mkdir(parents=True)
                for binary in ("rerevved.exe", "rexruntime.dll", "rexgpu-xenos.dll"):
                    (build / binary).write_bytes(binary.encode("ascii"))
                (build / "private.log").write_text("must not ship", encoding="ascii")
                extra = []
                if location == "build":
                    cli = build / "rexglue.exe"
                else:
                    cli = sdk / "bin/rexglue.exe"
                    if location == "cache":
                        (build / "CMakeCache.txt").write_text(
                            f"rexglue_DIR:PATH={config.as_posix()}\n", encoding="utf-8"
                        )
                    else:
                        extra = ["--sdk-bin", str(sdk / "bin")]
                        (build / "rexglue.exe").write_bytes(b"not the override")
                cli.write_bytes(b"selected server CLI")
                lock, launcher, shipped = self.launcher_args(root, pinned)
                result = self.run_package(build, output, *extra, *launcher, lock=lock)
                self.assertEqual(result.returncode, 0, result.stderr)
                archive_path = next(output.glob("rerevved-v*-windows-x64.zip"))
                prefix = archive_path.stem + "/"
                with zipfile.ZipFile(archive_path) as archive:
                    self.assertEqual(
                        set(archive.namelist()),
                        {prefix + name for name in NORMAL_FILES | shipped},
                    )
                    self.assertEqual(
                        archive.read(prefix + "rexglue.exe"), cli.read_bytes()
                    )
                    for name in (
                        "host-online.cmd",
                        "host-online.ps1",
                        "host-manual.cmd",
                        "ONLINE.txt",
                    ):
                        self.assertEqual(
                            archive.read(prefix + name),
                            (REPO / "scripts/packaging" / name).read_bytes(),
                        )
                self.assertTrue((output / "pkg" / archive_path.stem).is_dir())

    def test_windows_package_reports_missing_cli(self):
        for pinned in (False, True):
            with (
                self.subTest(pinned=pinned),
                tempfile.TemporaryDirectory() as directory,
            ):
                root = Path(directory)
                lock, launcher, _ = self.launcher_args(root, pinned)
                result = self.run_package(root, root / "output", *launcher, lock=lock)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Windows package needs rexglue.exe", result.stderr)
                result = self.run_package(
                    root,
                    root / "output",
                    "--sdk-bin",
                    str(root / "missing"),
                    *launcher,
                    lock=lock,
                )
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("--sdk-bin has no rexglue.exe", result.stderr)
                self.assertFalse((root / "output").exists())

    def make_build(self, root, platform="windows"):
        build = root / "build"
        build.mkdir()
        names = {
            "windows": (
                "rerevved.exe",
                "rexglue.exe",
                "rexruntime.dll",
                "rexgpu-xenos.dll",
            ),
            "linux": ("rerevved", "librexruntime.so", "librexgpu-xenos.so"),
        }[platform]
        for binary in names:
            (build / binary).write_bytes(binary.encode("ascii"))
        return build

    def test_developer_build_directory_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            build = self.make_build(root, "linux")
            (build / "CMakeCache.txt").write_text(
                "REREVVED_DEVELOPER:BOOL=ON\n", encoding="ascii"
            )
            result = self.run_package(build, root / "output", platform="linux")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("developer build", result.stderr)
            self.assertFalse((root / "output").exists())

    def test_developer_cache_values_are_rejected(self):
        for value in ("ON", "TRUE", "1", "-1", "1.0", "00", "notfound", " OFF"):
            with (
                self.subTest(value=value),
                tempfile.TemporaryDirectory() as directory,
            ):
                root = Path(directory)
                (root / "CMakeCache.txt").write_text(
                    f"REREVVED_DEVELOPER:BOOL={value}\n", encoding="ascii"
                )
                with self.assertRaisesRegex(SystemExit, "developer build"):
                    reject_developer_build(root)

    def test_release_cache_values_are_accepted(self):
        for value in ("OFF", "0", "FALSE", ""):
            with (
                self.subTest(value=value),
                tempfile.TemporaryDirectory() as directory,
            ):
                root = Path(directory)
                (root / "CMakeCache.txt").write_text(
                    f"REREVVED_DEVELOPER:BOOL={value}\n", encoding="ascii"
                )
                reject_developer_build(root)

    def test_bundled_mods_ship_disabled_in_both_archives(self):
        for platform in ("windows", "linux"):
            with (
                self.subTest(platform=platform),
                tempfile.TemporaryDirectory() as directory,
            ):
                root = Path(directory)
                build = self.make_build(root, platform)
                result = self.run_package(build, root / "output", platform=platform)
                self.assertEqual(result.returncode, 0, result.stderr)
                if platform == "windows":
                    archive_path = next((root / "output").glob("*.zip"))
                    with zipfile.ZipFile(archive_path) as archive:
                        names = set(archive.namelist())
                    prefix = archive_path.stem + "/"
                else:
                    archive_path = next((root / "output").glob("*.tar.gz"))
                    with tarfile.open(archive_path) as archive:
                        names = {m.name for m in archive.getmembers() if m.isfile()}
                    prefix = archive_path.name.removesuffix(".tar.gz") + "/"
                for name in MOD_NAMES:
                    self.assertIn(prefix + name, names)
                self.assertFalse(any(name.endswith("mod_order.txt") for name in names))

    def test_release_manifests_describe_the_archive(self):
        for platform, pattern, pinned in (
            ("windows", "rerevved-v*-windows-x64.zip", False),
            ("windows", "rerevved-v*-windows-x64.zip", True),
            ("linux", "rerevved-v*-linux-x64.tar.gz", False),
            ("linux", "rerevved-v*-linux-x64.tar.gz", True),
        ):
            with (
                self.subTest(platform=platform, pinned=pinned),
                tempfile.TemporaryDirectory() as directory,
            ):
                root = Path(directory)
                build = self.make_build(root, platform)
                output = root / "output"
                lock, launcher, _ = self.launcher_args(root, pinned)
                if platform != "windows":
                    launcher = []
                result = self.run_package(
                    build, output, *launcher, platform=platform, lock=lock
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                archive_path = next(output.glob(pattern))
                asset_path = output / f"rerevved-release-{platform}-x64.json"
                self.assertIn(str(asset_path), result.stdout)
                members = check_release_manifests(
                    self, archive_path, asset_path, f"{platform}-x64"
                )
                self.assertEqual(
                    json.loads(members["recomplauncher.json"]),
                    {
                        "format": 1,
                        "name": "ReRevved",
                        "repo": "ReRevvedRecomp/rerevved",
                        "start": {"program": ["rerevved.exe", "rerevved"]},
                    },
                )

    def test_asset_manifest_carries_the_version_notes(self):
        for notes, expected in (
            (
                b"- One\r\n\r\n**Bug Fixes**\r\n- Two\r\n",
                "- One\n\n**Bug Fixes**\n- Two",
            ),
            (b" \n", None),
            (None, None),
        ):
            with (
                self.subTest(notes=notes),
                tempfile.TemporaryDirectory() as directory,
            ):
                root = Path(directory)
                self.make_build(root, "windows")
                result = self.run_package(root / "build", root / "output", notes=notes)
                self.assertEqual(result.returncode, 0, result.stderr)
                asset_path = root / "output/rerevved-release-windows-x64.json"
                asset = json.loads(asset_path.read_text(encoding="ascii"))
                self.assertEqual(asset.get("notes"), expected)

    def package_with_lock(self, root, lock, *extra, platform="windows"):
        if not (root / "build").exists():
            self.make_build(root, platform)
        result = self.run_package(
            root / "build", root / "output", *extra, platform=platform, lock=lock
        )
        return result.returncode, result.stdout, result.stderr

    def launcher_lock(self, root, payload=b"launcher bytes", **changes):
        exe = root / "rerevved-launcher.exe"
        exe.write_bytes(payload)
        licenses = root / "rerevved-launcher-licenses.txt"
        licenses.write_bytes(b"launcher licenses")
        lock = {
            "repository": "https://github.com/ReRevvedRecomp/rerevved-launcher",
            "version": "1.2.3",
            "sha256": hashlib.sha256(payload).hexdigest(),
            "licenses_sha256": hashlib.sha256(b"launcher licenses").hexdigest(),
        }
        return exe, {**lock, **changes}

    def launcher_options(self, root):
        return [
            "--launcher-exe",
            str(root / "rerevved-launcher.exe"),
            "--launcher-licenses",
            str(root / "rerevved-launcher-licenses.txt"),
        ]

    def flat_launcher(self, root, platform, payload=b"flat launcher bytes"):
        asset = {
            "linux": "rerevved-launcher-linux-x64",
            "macos": "rerevved-launcher-macos-arm64",
        }[platform]
        binary = root / asset
        binary.write_bytes(payload)
        licenses = root / "rerevved-launcher-licenses.txt"
        licenses.write_bytes(b"launcher licenses")
        lock = {
            "repository": "https://github.com/ReRevvedRecomp/rerevved-launcher",
            "version": "1.2.3",
            "sha256": "ab" * 32,
            "licenses_sha256": hashlib.sha256(b"launcher licenses").hexdigest(),
            f"{platform}_sha256": hashlib.sha256(payload).hexdigest(),
        }
        options = [
            "--launcher-binary",
            str(binary),
            "--launcher-licenses",
            str(licenses),
        ]
        return binary, lock, options

    def test_no_launcher_lock_ships_no_launcher(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            code, out, err = self.package_with_lock(root, None)
            self.assertEqual(code, 0, err)
            self.assertEqual(out.count("packaging without rerevved-launcher.exe"), 1)
            archive_path = next((root / "output").glob("*.zip"))
            with zipfile.ZipFile(archive_path) as archive:
                self.assertFalse(
                    [
                        n
                        for n in archive.namelist()
                        if n.endswith("rerevved-launcher.exe")
                    ]
                )
            self.assertEqual(check(archive_path, "windows", launcher=False), [])

    def test_flat_linux_launcher_is_shipped_with_fixture_hashes(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            binary, lock, options = self.flat_launcher(root, "linux")
            self.make_build(root, "linux")
            (root / "build" / "rerevved").chmod(0o755)
            code, _, err = self.package_with_lock(
                root, lock, *options, platform="linux"
            )
            self.assertEqual(code, 0, err)
            archive_path = next((root / "output").glob("*.tar.gz"))
            members = check_release_manifests(
                self,
                archive_path,
                root / "output/rerevved-release-linux-x64.json",
                "linux-x64",
            )
            self.assertEqual(members["rerevved-launcher"], binary.read_bytes())
            self.assertEqual(check(archive_path, "linux", launcher=True), [])
            with tarfile.open(archive_path) as archive:
                launcher = archive.getmember(
                    archive_path.name.removesuffix(".tar.gz") + "/rerevved-launcher"
                )
                self.assertTrue(launcher.mode & 0o111)

    def test_flat_launcher_requires_a_platform_hash(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            binary = root / "rerevved-launcher-linux-x64"
            binary.write_bytes(b"flat launcher bytes")
            licenses = root / "rerevved-launcher-licenses.txt"
            licenses.write_bytes(b"launcher licenses")
            lock = self.launcher_lock(root)[1]
            code, _, err = self.package_with_lock(
                root,
                lock,
                "--launcher-binary",
                str(binary),
                "--launcher-licenses",
                str(licenses),
                platform="linux",
            )
            self.assertEqual(code, 2)
            self.assertIn("linux_sha256", err)

    def test_launcher_option_is_refused_without_a_lock(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            exe = root / "rerevved-launcher.exe"
            exe.write_bytes(b"launcher bytes")
            code, _, err = self.package_with_lock(
                root, None, "--launcher-exe", str(exe)
            )
            self.assertEqual(code, 2)
            self.assertIn("need a launcher pinned", err)
            self.assertFalse((root / "output").exists())

    def test_pinned_launcher_is_shipped_and_listed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            _, lock = self.launcher_lock(root)
            code, out, err = self.package_with_lock(
                root, lock, *self.launcher_options(root)
            )
            self.assertEqual(code, 0, err)
            self.assertNotIn("packaging without", out)
            archive_path = next((root / "output").glob("*.zip"))
            asset_path = root / "output" / "rerevved-release-windows-x64.json"
            members = check_release_manifests(
                self, archive_path, asset_path, "windows-x64"
            )
            licenses = "licenses/rerevved-launcher-licenses.txt"
            self.assertEqual(members["rerevved-launcher.exe"], b"launcher bytes")
            self.assertEqual(members[licenses], b"launcher licenses")
            manifest = json.loads(members["rerevved-release.json"])
            listed = {entry["path"]: entry for entry in manifest["files"]}
            self.assertEqual(listed["rerevved-launcher.exe"]["sha256"], lock["sha256"])
            self.assertEqual(listed[licenses]["sha256"], lock["licenses_sha256"])
            self.assertEqual(check(archive_path, "windows", launcher=True), [])
            self.assertEqual(
                check(archive_path, "windows", launcher=False),
                [
                    f"unexpected file: {licenses}",
                    "unexpected file: rerevved-launcher.exe",
                ],
            )

    def test_pinned_launcher_requires_the_option_and_the_hash(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            exe, lock = self.launcher_lock(root)
            code, _, err = self.package_with_lock(root, lock)
            self.assertEqual(code, 2)
            self.assertIn("require --launcher-exe", err)
            self.assertFalse((root / "output").exists())
            code, _, err = self.package_with_lock(
                root, lock, "--launcher-exe", str(exe)
            )
            self.assertEqual(code, 2)
            self.assertIn("go together", err)
            exe.write_bytes(b"another build")
            code, _, err = self.package_with_lock(
                root, lock, *self.launcher_options(root)
            )
            self.assertEqual(code, 1)
            self.assertIn("does not match rerevved-launcher.lock.json sha256", err)
            self.assertFalse((root / "output").exists())
            exe.write_bytes(b"launcher bytes")
            (root / "rerevved-launcher-licenses.txt").write_bytes(b"other notices")
            code, _, err = self.package_with_lock(
                root, lock, *self.launcher_options(root)
            )
            self.assertEqual(code, 1)
            self.assertIn(
                "does not match rerevved-launcher.lock.json licenses_sha256", err
            )
            self.assertFalse((root / "output").exists())
            options = self.launcher_options(root)
            options[1] = str(root / "missing.exe")
            code, _, err = self.package_with_lock(root, lock, *options)
            self.assertEqual(code, 1)
            self.assertIn("--launcher-exe is not a file", err)

    def test_manifest_launcher_entry_must_match_the_lock(self):
        lock = {"sha256": "ab" * 32, "licenses_sha256": "ef" * 32}
        entry = {"path": "rerevved-launcher.exe", "size": 1, "sha256": "ab" * 32}
        notices = {
            "path": "licenses/rerevved-launcher-licenses.txt",
            "size": 1,
            "sha256": "ef" * 32,
        }
        other = {"path": "README.txt", "size": 1, "sha256": "cd" * 32}
        package.check_launcher_entry([other, entry, notices], lock)
        package.check_launcher_entry([other], None)
        for files, pinned, message in (
            ([other, notices], lock, "launcher.exe is not in the release"),
            ([other, entry], lock, "licenses.txt is not in the release"),
            ([entry, entry, notices], lock, "is not in the release manifest"),
            ([{**entry, "sha256": "cd" * 32}, notices], lock, "does not match"),
            ([entry, {**notices, "sha256": "cd" * 32}], lock, "does not match"),
            ([other, entry], None, "unpinned rerevved-launcher.exe is staged"),
            ([other, notices], None, "unpinned licenses/rerevved-launcher"),
        ):
            with self.subTest(message=message):
                with self.assertRaisesRegex(SystemExit, message):
                    package.check_launcher_entry(files, pinned)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            _, lock = self.launcher_lock(root)
            real = package.release_files

            def wrong_hash(stage):
                return [
                    {**item, "sha256": "0" * 64}
                    if item["path"] == "rerevved-launcher.exe"
                    else item
                    for item in real(stage)
                ]

            with mock.patch.object(package, "release_files", wrong_hash):
                code, _, err = self.package_with_lock(
                    root, lock, *self.launcher_options(root)
                )
            self.assertEqual(code, 1)
            self.assertIn("manifest sha256", err)
            self.assertEqual(list((root / "output").glob("*.zip")), [])

    def test_staged_launcher_must_match_the_lock(self):
        real_copy = shutil.copy2
        for name in ("rerevved-launcher.exe", "rerevved-launcher-licenses.txt"):

            def corrupting_copy(source, destination, name=name, **kwargs):
                result = real_copy(source, destination, **kwargs)
                if Path(destination).name == name:
                    Path(destination).write_bytes(b"changed after the check")
                return result

            with (
                self.subTest(name=name),
                tempfile.TemporaryDirectory() as directory,
            ):
                root = Path(directory)
                _, lock = self.launcher_lock(root)
                with mock.patch.object(package.shutil, "copy2", corrupting_copy):
                    code, _, err = self.package_with_lock(
                        root, lock, *self.launcher_options(root)
                    )
                self.assertEqual(code, 1)
                self.assertIn("does not match rerevved-launcher.lock.json", err)
                self.assertEqual(list((root / "output").glob("*.zip")), [])
                self.assertEqual(list((root / "output").glob("*.json")), [])

    def test_launcher_is_refused_off_windows_and_for_a_bad_lock(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            _, lock = self.launcher_lock(root)
            code, _, err = self.package_with_lock(
                root, lock, *self.launcher_options(root), platform="linux"
            )
            self.assertEqual(code, 2)
            self.assertIn("Windows packages only", err)
            self.assertFalse((root / "output").exists())
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            code, _, err = self.package_with_lock(root, {"repository": "x"})
            self.assertEqual(code, 2)
            self.assertIn("Launcher lock", err)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            _, lock = self.launcher_lock(root)
            code, out, err = self.package_with_lock(root, lock, platform="linux")
            self.assertEqual(code, 0, err)
            self.assertIn("no linux_sha256", out)
            archive_path = next((root / "output").glob("*.tar.gz"))
            with tarfile.open(archive_path) as archive:
                self.assertFalse(
                    [
                        m.name
                        for m in archive.getmembers()
                        if m.name.endswith("rerevved-launcher")
                    ]
                )

    def test_staged_symlink_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            stage = Path(directory) / "stage"
            stage.mkdir()
            (stage / "real.txt").write_bytes(b"data")
            try:
                (stage / "link.txt").symlink_to("real.txt")
            except OSError:
                self.skipTest("symlinks unavailable")
            with self.assertRaisesRegex(SystemExit, "error: staged symlink"):
                package.release_files(stage)

    def test_bundled_mods_are_validated(self):
        with_assets = MODS_WITH_ASSETS[0]
        first = next(
            mod
            for mod in BUNDLED_MODS
            if "main.lua" in package.mod_files(mod) and mod not in MODS_WITH_ASSETS
        )
        exact = "must contain exactly the bundled mods"
        unexpected = "unexpected entry in bundled mod"
        cases = {
            "missing": (lambda mods: shutil.rmtree(mods / first), exact),
            "unknown": (lambda mods: (mods / "unbundled-mod").mkdir(), exact),
            "code": (lambda mods: (mods / first / "code").mkdir(), unexpected),
            "assets": (lambda mods: (mods / first / "assets").mkdir(), unexpected),
            "content": (lambda mods: (mods / first / "content").mkdir(), unexpected),
            "loose-asset": (
                lambda mods: (mods / with_assets / "content" / "icon.png").write_bytes(
                    b"png"
                ),
                unexpected,
            ),
            "no-archive": (
                lambda mods: (mods / with_assets / "content" / "dlc.fpk").unlink(),
                "lacks content/dlc.fpk",
            ),
            "binary": (
                lambda mods: (mods / first / "mod.dll").write_bytes(b"MZ"),
                unexpected,
            ),
            "bytecode": (
                lambda mods: (mods / first / "main.lua").write_bytes(b"\x1bLuaU"),
                "main.lua is not text",
            ),
            "missing-voice": (
                lambda mods: (mods / "canada/voice/can92vox600.mp3").unlink(),
                "lacks voice/can92vox600.mp3",
            ),
            "no-script": (
                lambda mods: (mods / first / "main.lua").unlink(),
                "lacks main.lua",
            ),
            "identity": (
                lambda mods: (mods / first / "mod.toml").write_text(
                    (mods / with_assets / "mod.toml").read_text(encoding="ascii"),
                    encoding="ascii",
                ),
                "is not a Lua rules package",
            ),
        }
        for name, (damage, message) in cases.items():
            with self.subTest(case=name), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                build = self.make_build(root)
                mods = write_mods(root / "mods")
                damage(mods)
                result = self.run_package(build, root / "output", mods=mods)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr)
                self.assertNotIn("Traceback", result.stderr)
                self.assertFalse((root / "output").exists())
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            build = self.make_build(root)
            mods = write_mods(root / "mods", kind="native")
            result = self.run_package(build, root / "output", mods=mods)
            self.assertIn("is not a Lua rules package", result.stderr)

    def test_bundled_maps_are_validated(self):
        first = BUNDLED_MAPS[0]
        cases = {
            "missing": lambda maps: (maps / first / "asset-pack.toml").unlink(),
            "extra": lambda maps: (maps / first / "extra.txt").write_text("x"),
            "empty": lambda maps: (
                maps / first / "assets/map-pack/dlc.fpk"
            ).write_bytes(b""),
        }
        for name, damage in cases.items():
            with self.subTest(case=name), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                build = self.make_build(root)
                maps = write_maps(root / "maps")
                damage(maps)
                result = self.run_package(build, root / "output", maps=maps)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(f"bundled map {first}", result.stderr)
                self.assertNotIn("Traceback", result.stderr)
                self.assertFalse((root / "output").exists())


class MacOSPackageTests(unittest.TestCase):
    def make_runtime(self, root):
        for name in package.BINARIES["macos"]:
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"Mach-O fixture")
        icd = root / package.MACOS_ICD
        icd.parent.mkdir(parents=True, exist_ok=True)
        icd.write_text(
            '{"ICD":{"library_path":"../../../lib/libMoltenVK.dylib"}}',
            encoding="ascii",
        )

    def test_macos_package_keeps_only_allowlisted_runtime_and_content(self):
        for pinned in (False, True):
            with (
                self.subTest(pinned=pinned),
                tempfile.TemporaryDirectory() as directory,
            ):
                self.check_macos_package(Path(directory), pinned)

    def check_macos_package(self, root, pinned):
        build = root / "build"
        output = root / "output"
        notices = root / "notices"
        self.make_runtime(build)
        (build / "private.log").write_text("excluded", encoding="ascii")
        notices.mkdir()
        for filename in package.MACOS_LICENSES:
            (notices / filename).write_text(filename, encoding="ascii")
        lock_path = root / "rerevved-launcher.lock.json"
        launcher_options = []
        if pinned:
            binary = root / "rerevved-launcher-macos-arm64"
            binary.write_bytes(b"flat launcher bytes")
            launcher_licenses = root / "rerevved-launcher-licenses.txt"
            launcher_licenses.write_bytes(b"launcher licenses")
            lock = {
                "repository": "https://github.com/ReRevvedRecomp/rerevved-launcher",
                "version": "1.2.3",
                "sha256": "0" * 64,
                "licenses_sha256": hashlib.sha256(b"launcher licenses").hexdigest(),
                "macos_sha256": hashlib.sha256(b"flat launcher bytes").hexdigest(),
            }
            lock_path.write_text(json.dumps(lock), encoding="ascii")
            launcher_options = [
                "--launcher-binary",
                str(binary),
                "--launcher-licenses",
                str(launcher_licenses),
            ]
        argv = [
            "package.py",
            "--platform",
            "macos",
            "--build-dir",
            str(build),
            "--out-dir",
            str(output),
            "--mods-dir",
            str(write_mods(root / "mods")),
            "--maps-dir",
            str(write_maps(root / "maps")),
            "--macos-licenses",
            str(notices),
            *launcher_options,
        ]
        with (
            mock.patch.object(package, "LAUNCHER_LOCK", lock_path),
            mock.patch.object(package, "RELEASE_NOTES", root / "release-notes"),
            mock.patch.object(sys, "argv", argv),
            mock.patch.object(package, "prepare_macos_runtime") as prepare,
        ):
            package.main()
        archive_path = next(output.glob("rerevved-v*-macos-arm64.tar.gz"))
        stage = output / "pkg" / archive_path.name.removesuffix(".tar.gz")
        prepare.assert_called_once_with(stage)
        members = check_release_manifests(
            self,
            archive_path,
            output / "rerevved-release-macos-arm64.json",
            "macos-arm64",
        )
        self.assertEqual(
            set(members), package.expected_entries("macos", launcher=pinned)[1]
        )
        self.assertIn(b"not notarized", members["README.txt"])
        for filename in package.MACOS_LICENSES:
            self.assertEqual(members["licenses/" + filename], filename.encode("ascii"))
        if pinned:
            self.assertEqual(members["rerevved-launcher"], b"flat launcher bytes")
        else:
            self.assertNotIn("rerevved-launcher", members)

    def test_relocation_precedes_signing_and_executable_is_signed_last(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.make_runtime(root)
            with (
                mock.patch.object(
                    package,
                    "macos_dependencies",
                    return_value=["/sdk/lib/librexruntime.dylib"],
                ),
                mock.patch.object(
                    package, "macos_rpaths", return_value=["/opt/homebrew/lib"]
                ),
                mock.patch.object(package, "macos_tool") as tool,
                mock.patch.object(package, "check_macos_linkage") as validate,
            ):
                package.prepare_macos_runtime(root)
            calls = [call.args for call in tool.call_args_list]
            signatures = [i for i, call in enumerate(calls) if call[0] == "codesign"]
            edits = [
                i for i, call in enumerate(calls) if call[0] == "install_name_tool"
            ]
            self.assertLess(max(edits), min(signatures))
            self.assertEqual(len(signatures), len(package.BINARIES["macos"]))
            self.assertEqual(calls[-1][-1], str(root / "rerevved"))
            self.assertEqual(
                calls[-1][1:-1], ("--force", "--sign", "-", "--timestamp=none")
            )
            relative = "@loader_path/../../librexruntime.dylib"
            self.assertTrue(any(relative in call for call in calls))
            validate.assert_called_once_with(root)

    def test_macos_linkage_rejects_external_paths_wrong_arch_and_newer_os(self):
        cases = (
            (
                "valid",
                "@loader_path/librexruntime.dylib",
                "arm64",
                "13.3",
                "@loader_path",
            ),
            (
                "external",
                "/opt/homebrew/lib/librexruntime.dylib",
                "arm64",
                "13.3",
                "@loader_path",
            ),
            (
                "arch",
                "@loader_path/librexruntime.dylib",
                "x86_64",
                "13.3",
                "@loader_path",
            ),
            ("os", "@loader_path/librexruntime.dylib", "arm64", "14.0", "@loader_path"),
            ("rpath", "@loader_path/librexruntime.dylib", "arm64", "13.3", "/sdk/lib"),
        )
        for label, dependency, arch, minimum, rpath in cases:
            with self.subTest(label=label), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                self.make_runtime(root)

                def tool(*command):
                    if command[0] == "lipo":
                        return arch + "\n"
                    if command[:2] == ("otool", "-l"):
                        return (
                            "cmd LC_BUILD_VERSION\n"
                            f"    minos {minimum}\n"
                            "cmd LC_RPATH\n    cmdsize 32\n"
                            f"    path {rpath} (offset 12)\n"
                        )
                    if command[:2] == ("otool", "-L"):
                        path = Path(command[-1])
                        identity = (
                            f"\t@rpath/{path.name} (compatibility version 1.0.0)\n"
                            if path.suffix == ".dylib"
                            else ""
                        )
                        linked = (
                            dependency
                            if path.name == "rerevved"
                            else "/usr/lib/libSystem.B.dylib"
                        )
                        return (
                            f"{path}:\n{identity}\t{linked} "
                            "(compatibility version 1.0.0)\n"
                        )
                    return ""

                with mock.patch.object(package, "macos_tool", side_effect=tool):
                    if label == "valid":
                        package.check_macos_linkage(root)
                        icd = root / package.MACOS_ICD
                        icd.write_text(
                            json.dumps({"ICD": {"library_path": "/external/MoltenVK"}}),
                            encoding="ascii",
                        )
                        with self.assertRaisesRegex(SystemExit, "ICD"):
                            package.check_macos_linkage(root)
                    else:
                        with self.assertRaises(SystemExit):
                            package.check_macos_linkage(root)


class AssembleModsTests(unittest.TestCase):
    """Rejections that keep a release from bundling the wrong mods."""

    def git(self, root, *args):
        subprocess.run(["git", "-C", str(root), *args], check=True, capture_output=True)

    def make_checkout(self, root, title_commit):
        checkout = root / "mods-src"
        checkout.mkdir()
        self.git(checkout, "init", "-q")
        (checkout / "rerevved-api.lock.json").write_text(
            f'{{"commit": "{title_commit}"}}\n', encoding="ascii"
        )
        self.git(checkout, "add", "rerevved-api.lock.json")
        self.git(
            checkout,
            "-c",
            "user.name=t",
            "-c",
            "user.email=t@example.invalid",
            "commit",
            "-q",
            "-m",
            "lock",
        )
        commit = subprocess.run(
            ["git", "-C", str(checkout), "rev-parse", "HEAD"],
            check=True,
            capture_output=True,
            text=True,
        ).stdout.strip()
        return checkout, commit

    def run_assemble(self, root, checkout, locked):
        lock = root / "rerevved-mods.lock.json"
        lock.write_text(f'{{"commit": "{locked}"}}\n', encoding="ascii")
        script = (
            "import sys, pathlib; sys.path.insert(0, sys.argv[1]); "
            "import assemble_mods; assemble_mods.LOCK = pathlib.Path(sys.argv[2]); "
            "sys.argv = ['assemble_mods', '--mods-checkout', sys.argv[3], "
            "'--out', sys.argv[4], '--maps-out', sys.argv[5]]; assemble_mods.main()"
        )
        return subprocess.run(
            [
                sys.executable,
                "-c",
                script,
                str(REPO / "scripts"),
                str(lock),
                str(checkout),
                str(root / "out"),
                str(root / "maps-out"),
            ],
            capture_output=True,
            text=True,
        )

    def title_head(self):
        return subprocess.run(
            ["git", "-C", str(REPO), "rev-parse", "HEAD"],
            check=True,
            capture_output=True,
            text=True,
        ).stdout.strip()

    def test_rejects_other_commit(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            checkout, _ = self.make_checkout(root, self.title_head())
            result = self.run_assemble(root, checkout, "0" * 40)
            self.assertIn("must be rerevved-mods at " + "0" * 40, result.stderr)
            self.assertFalse((root / "out").exists())

    def test_rejects_untracked_file(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            checkout, commit = self.make_checkout(root, self.title_head())
            (checkout / "extra.dds").write_bytes(b"x")
            result = self.run_assemble(root, checkout, commit)
            self.assertIn("checkout has local changes", result.stderr)

    def test_rejects_unknown_title_lock(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            checkout, commit = self.make_checkout(root, "f" * 40)
            result = self.run_assemble(root, checkout, commit)
            self.assertIn("is not in this checkout's history", result.stderr)

    def test_rejects_existing_output(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            checkout, commit = self.make_checkout(root, self.title_head())
            (root / "out").mkdir()
            result = self.run_assemble(root, checkout, commit)
            self.assertIn("output already exists", result.stderr)

    def test_host_launchers_are_ascii_crlf(self):
        for name in ("host-online.cmd", "host-manual.cmd"):
            data = (REPO / "scripts/packaging" / name).read_bytes()
            data.decode("ascii")
            self.assertIn(b"\r\n", data)
            self.assertNotIn(b"\n", data.replace(b"\r\n", b""))
            self.assertNotIn(b"\r", data.replace(b"\r\n", b""))


WINDOWS_INVENTORY = (
    "LICENSE.txt",
    "ONLINE.txt",
    "README.txt",
    "asset-overrides/default_asset_order.txt",
    "asset-overrides/rerevved-logo/asset-pack.toml",
    "asset-overrides/rerevved-logo/assets/file-data/GFX_MainMenu_logo.dds",
    "button-icons/xelu-light/0.dds",
    "button-icons/xelu-light/1.dds",
    "button-icons/xelu-light/2.dds",
    "button-icons/xelu-light/3.dds",
    "button-icons/xelu-light/4.dds",
    "button-icons/xelu-light/5.dds",
    "button-icons/xelu-light/6.dds",
    "button-icons/xelu-light/7.dds",
    "button-icons/xelu-light/8.dds",
    "button-icons/xelu-light/9.dds",
    "button-icons/xelu-light/A.dds",
    "button-icons/xelu-light/Alt.dds",
    "button-icons/xelu-light/B.dds",
    "button-icons/xelu-light/Backspace.dds",
    "button-icons/xelu-light/Backtick.dds",
    "button-icons/xelu-light/C.dds",
    "button-icons/xelu-light/CapsLock.dds",
    "button-icons/xelu-light/Control.dds",
    "button-icons/xelu-light/D.dds",
    "button-icons/xelu-light/Delete.dds",
    "button-icons/xelu-light/Down.dds",
    "button-icons/xelu-light/E.dds",
    "button-icons/xelu-light/End.dds",
    "button-icons/xelu-light/Escape.dds",
    "button-icons/xelu-light/F.dds",
    "button-icons/xelu-light/F1.dds",
    "button-icons/xelu-light/F10.dds",
    "button-icons/xelu-light/F11.dds",
    "button-icons/xelu-light/F12.dds",
    "button-icons/xelu-light/F2.dds",
    "button-icons/xelu-light/F3.dds",
    "button-icons/xelu-light/F4.dds",
    "button-icons/xelu-light/F5.dds",
    "button-icons/xelu-light/F6.dds",
    "button-icons/xelu-light/F7.dds",
    "button-icons/xelu-light/F8.dds",
    "button-icons/xelu-light/F9.dds",
    "button-icons/xelu-light/G.dds",
    "button-icons/xelu-light/H.dds",
    "button-icons/xelu-light/Home.dds",
    "button-icons/xelu-light/I.dds",
    "button-icons/xelu-light/Insert.dds",
    "button-icons/xelu-light/J.dds",
    "button-icons/xelu-light/K.dds",
    "button-icons/xelu-light/L.dds",
    "button-icons/xelu-light/LBracket.dds",
    "button-icons/xelu-light/LMB.dds",
    "button-icons/xelu-light/Left.dds",
    "button-icons/xelu-light/M.dds",
    "button-icons/xelu-light/MMB.dds",
    "button-icons/xelu-light/Minus.dds",
    "button-icons/xelu-light/N.dds",
    "button-icons/xelu-light/NumLock.dds",
    "button-icons/xelu-light/O.dds",
    "button-icons/xelu-light/P.dds",
    "button-icons/xelu-light/PageDown.dds",
    "button-icons/xelu-light/PageUp.dds",
    "button-icons/xelu-light/Plus.dds",
    "button-icons/xelu-light/PrintScreen.dds",
    "button-icons/xelu-light/Q.dds",
    "button-icons/xelu-light/Quote.dds",
    "button-icons/xelu-light/R.dds",
    "button-icons/xelu-light/RBracket.dds",
    "button-icons/xelu-light/RMB.dds",
    "button-icons/xelu-light/Return.dds",
    "button-icons/xelu-light/Right.dds",
    "button-icons/xelu-light/S.dds",
    "button-icons/xelu-light/Semicolon.dds",
    "button-icons/xelu-light/Shift.dds",
    "button-icons/xelu-light/Slash.dds",
    "button-icons/xelu-light/Space.dds",
    "button-icons/xelu-light/T.dds",
    "button-icons/xelu-light/Tab.dds",
    "button-icons/xelu-light/U.dds",
    "button-icons/xelu-light/Up.dds",
    "button-icons/xelu-light/V.dds",
    "button-icons/xelu-light/W.dds",
    "button-icons/xelu-light/X.dds",
    "button-icons/xelu-light/Y.dds",
    "button-icons/xelu-light/Z.dds",
    "dlc/README.txt",
    "gamecontrollerdb.txt",
    "host-manual.cmd",
    "host-online.cmd",
    "host-online.ps1",
    "licenses/REXGLUE-LICENSE.txt",
    "licenses/sdl-gamecontrollerdb-LICENSE",
    "licenses/xelu-prompts-PROVENANCE.md",
    "licenses/xelu-prompts-Readme.txt",
    "maps/rerevved-climates/asset-pack.toml",
    "maps/rerevved-climates/assets/map-pack/dlc.fpk",
    "maps/rerevved-inland-water/asset-pack.toml",
    "maps/rerevved-inland-water/assets/map-pack/dlc.fpk",
    "maps/rerevved-islands/asset-pack.toml",
    "maps/rerevved-islands/assets/map-pack/dlc.fpk",
    "maps/rerevved-landmasses/asset-pack.toml",
    "maps/rerevved-landmasses/assets/map-pack/dlc.fpk",
    "maps/rerevved-matchups/asset-pack.toml",
    "maps/rerevved-matchups/assets/map-pack/dlc.fpk",
    "maps/rerevved-real-world/asset-pack.toml",
    "maps/rerevved-real-world/assets/map-pack/dlc.fpk",
    "mods/air-upgrades/content/dlc.fpk",
    "mods/air-upgrades/main.lua",
    "mods/air-upgrades/mod.toml",
    "mods/canada/achievement_win.dds",
    "mods/canada/civilization.toml",
    "mods/canada/content/dlc.fpk",
    "mods/canada/icon.dds",
    "mods/canada/leader.dds",
    "mods/canada/leader_large.dds",
    "mods/canada/mod.toml",
    "mods/canada/music.mp3",
    "mods/canada/music_short.mp3",
    "mods/canada/rules.lua",
    "mods/canada/voice/can92vox1.mp3",
    "mods/canada/voice/can92vox10.mp3",
    "mods/canada/voice/can92vox100.mp3",
    "mods/canada/voice/can92vox1000.mp3",
    "mods/canada/voice/can92vox1010.mp3",
    "mods/canada/voice/can92vox1100.mp3",
    "mods/canada/voice/can92vox1110.mp3",
    "mods/canada/voice/can92vox120.mp3",
    "mods/canada/voice/can92vox1200.mp3",
    "mods/canada/voice/can92vox1220.mp3",
    "mods/canada/voice/can92vox20.mp3",
    "mods/canada/voice/can92vox500.mp3",
    "mods/canada/voice/can92vox510.mp3",
    "mods/canada/voice/can92vox600.mp3",
    "mods/canada/voice/can92vox700.mp3",
    "mods/canada/voice/can92vox710.mp3",
    "mods/canada/voice/can92vox800.mp3",
    "mods/canada/voice/can92vox810.mp3",
    "mods/canada/voice/can92vox900.mp3",
    "mods/canada/voice/can92vox910.mp3",
    "mods/cataphracts-defense/main.lua",
    "mods/cataphracts-defense/mod.toml",
    "mods/chinese-archer-attack/main.lua",
    "mods/chinese-archer-attack/mod.toml",
    "mods/chinese-library-gold/main.lua",
    "mods/chinese-library-gold/mod.toml",
    "mods/crossbow-archers/main.lua",
    "mods/crossbow-archers/mod.toml",
    "mods/founding-militia/main.lua",
    "mods/founding-militia/mod.toml",
    "mods/hills-production/main.lua",
    "mods/hills-production/mod.toml",
    "mods/hoplite-loyalty/main.lua",
    "mods/hoplite-loyalty/mod.toml",
    "mods/jaguar-woodsman/main.lua",
    "mods/jaguar-woodsman/mod.toml",
    "mods/keshik-movement/main.lua",
    "mods/keshik-movement/mod.toml",
    "mods/mongol-horseback/main.lua",
    "mods/mongol-horseback/mod.toml",
    "mods/naval-warfare/content/dlc.fpk",
    "mods/naval-warfare/main.lua",
    "mods/naval-warfare/mod.toml",
    "mods/stonehenge-religion/main.lua",
    "mods/stonehenge-religion/mod.toml",
    "recomplauncher.json",
    "rerevved-release.json",
    "rerevved.exe",
    "rexglue.exe",
    "rexgpu-xenos.dll",
    "rexruntime.dll",
)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def native_pack_contents():
    """A synthetic pack in the loader's layout as {relative path: bytes}; no retail bytes."""
    dxil, spirv = b"DXBC", b"\x03\x02\x23\x07"
    digest = "ab" * 32
    stage = (
        f'schema_version = 1\nid = "stage-1"\nstage = "vs"\n'
        f'word_sha256 = "{digest}"\ncode_sha256 = "{digest}"\n'
        f'container_sha256 = "{digest}"\ntranslation_sha256 = "{digest}"\n\n'
        f'[[variants]]\ndxil = "{sha(dxil)}"\nspirv = "{sha(spirv)}"\n'
    )
    manifest = (
        "schema_version = 1\ncontrol_abi_version = 1\nmetadata_schema_version = 1\n"
        f'corpus_sha256 = "{digest}"\nstages = ["stage-1"]\nfamilies = ["scene"]\n\n'
        f'[toolchain]\nadapter_sha256 = "{digest}"\ncompiler = "test"\n'
    )
    return {
        "pack.toml": manifest.encode("ascii"),
        "stages/stage-1/stage.toml": stage.encode("ascii"),
        f"objects/{sha(dxil)}.dxil": dxil,
        f"objects/{sha(spirv)}.spv": spirv,
        "scene/family.toml": b'schema_version = 1\nfamily = "scene"\ncontract = "x"\n',
    }


def write_native_pack(root, contents=None):
    for relative, data in (contents or native_pack_contents()).items():
        path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    return root


def make_junction(link, target):
    """Create a Windows junction, or skip the calling test."""
    if sys.platform != "win32":
        raise unittest.SkipTest("junctions are Windows-only")
    result = subprocess.run(
        ["cmd", "/c", "mklink", "/J", str(link), str(target)], capture_output=True
    )
    if result.returncode:
        raise unittest.SkipTest("cannot create a junction")


class NativePackTests(unittest.TestCase):
    run_package = PackageTests.run_package
    make_build = PackageTests.make_build

    def setUp(self):
        # Keep every case independent of a launcher lock in the checkout.
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        patch = mock.patch.object(
            package, "LAUNCHER_LOCK", Path(scratch.name) / "rerevved-launcher.lock.json"
        )
        patch.start()
        self.addCleanup(patch.stop)

    def run_pack(self, root, *extra, build=None):
        return self.run_package(
            build or self.make_build(root),
            root / "output",
            "--native-shader-pack",
            str(write_native_pack(root / "pack")),
            *extra,
        )

    def pack_argv(self, root, build, pack=None, platform="windows", *extra):
        mods, maps = write_mods(root / "mods"), write_maps(root / "maps")
        return [
            "package.py",
            "--platform",
            platform,
            "--build-dir",
            str(build),
            "--out-dir",
            str(root / "output"),
            "--mods-dir",
            str(mods),
            "--maps-dir",
            str(maps),
            "--native-shader-pack",
            str(pack or write_native_pack(root / "pack")),
            *extra,
        ]

    def package_pack(self, root, build=None, pack=None):
        """Run the normal package with the optional native shader pack."""
        build = build or self.make_build(root)
        with (
            mock.patch.object(sys, "argv", self.pack_argv(root, build, pack)),
            mock.patch.object(package, "RELEASE_NOTES", root / "release-notes"),
            mock.patch("builtins.print"),
        ):
            package.main()
        return root / "output" / f"rerevved-v{package.read_version()}-windows-x64.zip"

    def test_pack_keeps_xenos_and_uses_normal_archive_identity(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            archive = self.package_pack(root)
            self.assertEqual(check(archive, "windows", native_pack=True), [])
            members = check_release_manifests(
                self,
                archive,
                root / "output/rerevved-release-windows-x64.json",
                "windows-x64",
            )
            self.assertIn("rexgpu-xenos.dll", members)
            for name, data in native_pack_contents().items():
                self.assertEqual(members["native-shaders/" + name], data)

    def test_pack_does_not_weaken_the_developer_rejection(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            build = self.make_build(root)
            (build / "CMakeCache.txt").write_text(
                "REREVVED_DEVELOPER:BOOL=ON\n", encoding="ascii"
            )
            with self.assertRaisesRegex(SystemExit, "developer build"):
                self.package_pack(root, build=build)
            self.assertFalse((root / "output").exists())

    def test_xenos_plugin_is_required_in_the_build(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            build = self.make_build(root)
            (build / "rexgpu-xenos.dll").unlink()
            result = self.run_pack(root, build=build)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("missing release binaries", result.stderr)

    def test_the_staged_copy_is_checked(self):
        real_copy = package.copy_native_pack

        def corrupting_copy(pack, destination):
            real_copy(pack, destination)
            (destination / "scene" / "family.toml").write_bytes(b"")

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            with mock.patch.object(package, "copy_native_pack", corrupting_copy):
                with self.assertRaisesRegex(SystemExit, "empty file"):
                    self.package_pack(root)

    def test_staging_copies_exactly_the_validated_files(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            pack = write_native_pack(root / "pack")
            package.copy_native_pack(pack, root / "staged")
            staged = {
                p.relative_to(root / "staged").as_posix(): p.read_bytes()
                for p in (root / "staged").rglob("*")
                if p.is_file()
            }
            self.assertEqual(staged, native_pack_contents())

    def test_pack_inside_or_around_the_output_is_refused_first(self):
        for layout in ("pack-inside-out", "out-inside-pack", "same"):
            with self.subTest(layout), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                build = self.make_build(root)
                if layout == "pack-inside-out":
                    out = root / "output"
                    pack = write_native_pack(out / "pkg" / "mine")
                elif layout == "out-inside-pack":
                    pack = write_native_pack(root / "pack")
                    out = pack / "output"
                else:
                    pack = write_native_pack(root / "output")
                    out = pack
                marker = pack / "pack.toml"
                before = marker.read_bytes()
                argv = self.pack_argv(root, build, pack)
                argv[argv.index("--out-dir") + 1] = str(out)
                with mock.patch.object(sys, "argv", argv):
                    with self.assertRaisesRegex(SystemExit, "overlaps the output"):
                        package.main()
                self.assertEqual(marker.read_bytes(), before)
                self.assertFalse(
                    (
                        out / "pkg" / f"rerevved-v{package.read_version()}-windows-x64"
                    ).exists()
                )

    def test_native_pack_is_validated(self):
        def drop(relative):
            return lambda pack: (pack / relative).unlink()

        def write(relative, data):
            return lambda pack: (pack / relative).write_bytes(data)

        object_name = next(n for n in native_pack_contents() if n.endswith(".dxil"))
        mutations = {
            "unlisted file": write("notes.txt", b"x"),
            "mismatched object": write(object_name, b"other"),
            "empty object": write(object_name, b""),
            "empty family": write("scene/family.toml", b""),
            "no manifest": drop("pack.toml"),
            "invalid manifest": write("pack.toml", b"not toml ["),
            "non-UTF-8 manifest": write("pack.toml", b"a = '\xff'\n"),
            "oversized metadata": write(
                "scene/family.toml", b"#" * (package.PACK_METADATA_BOUND + 1)
            ),
        }
        for label, mutate in mutations.items():
            with self.subTest(label), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                pack = write_native_pack(root / "pack")
                mutate(pack)
                with self.assertRaises(SystemExit):
                    self.package_pack(root, pack=pack)
                self.assertFalse((root / "output").exists())

    def test_pack_manifests_reject_binary_and_lfs_content(self):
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
                    with tempfile.TemporaryDirectory() as directory:
                        root = Path(directory)
                        with self.assertRaisesRegex(SystemExit, reason):
                            self.package_pack(
                                root,
                                pack=write_native_pack(
                                    root / "pack",
                                    {**native_pack_contents(), name: data},
                                ),
                            )

    def test_original_microcode_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            pack = write_native_pack(root / "pack")
            code = b"\0" * 12
            path = pack / "objects" / f"{sha(code)}.ucode.be.bin"
            path.write_bytes(code)
            with self.assertRaisesRegex(SystemExit, "unexpected entry"):
                package.check_native_pack(pack)

    def test_object_format_signatures_are_required(self):
        for extension, label, invalid in (
            ("dxil", "DXIL", b"not dxil"),
            ("spv", "SPIR-V", b"not spirv"),
        ):
            with (
                self.subTest(extension=extension),
                tempfile.TemporaryDirectory() as directory,
            ):
                root = Path(directory)
                contents = native_pack_contents()
                old = next(name for name in contents if name.endswith(f".{extension}"))
                contents.pop(old)
                contents[f"objects/{sha(invalid)}.{extension}"] = invalid
                pack = write_native_pack(root / "pack", contents)
                with self.assertRaisesRegex(SystemExit, f"invalid {label} signature"):
                    package.check_native_pack(pack)

    def test_manifest_content_beyond_the_contract_is_the_loaders_check(self):
        contents = native_pack_contents()
        contents["pack.toml"] = "# caf\u00e9\nunrelated = 1\n".encode("utf-8")
        contents["scene/family.toml"] = b"anything = [1]\n"
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            pack = write_native_pack(root / "pack", contents)
            archive = self.package_pack(root, pack=pack)
            self.assertEqual(check(archive, "windows", native_pack=True), [])

    def test_oversized_object_is_rejected_in_bounded_reads(self):
        big = b"\0" * (package.PACK_OBJECT_BOUND + 1)
        contents = native_pack_contents()
        contents[f"objects/{sha(big)}.dxil"] = big
        with tempfile.TemporaryDirectory() as directory:
            pack = write_native_pack(Path(directory), contents)
            with self.assertRaisesRegex(SystemExit, "over the size bound"):
                package.check_native_pack(pack)
        read = []

        class Stream:
            def read(self, size):
                read.append(size)
                return b"x" * size

        self.assertEqual(
            package.pack_file_problem("scene/family.toml", Stream()),
            "over the size bound: scene/family.toml",
        )
        self.assertLessEqual(max(read), 65536)
        self.assertEqual(sum(read), package.PACK_METADATA_BOUND + 1)

    def test_pack_ids_follow_the_loader_and_windows_rules(self):
        for name in ("stage-1", "a", "0f", "a.b_c-d", "x" * 64):
            self.assertTrue(package.valid_pack_id(name), name)
        for name in (
            "",
            ".",
            "..",
            "a..b",
            "a.",
            "stages.",
            "-a",
            "_a",
            "A",
            "x" * 65,
            "con",
            "nul",
            "com1",
            "lpt9",
            "aux.txt",
        ):
            self.assertFalse(package.valid_pack_id(name), name)
        for family in (
            "objects/family.toml",
            "stages/family.toml",
            "scene/family.toml",
        ):
            self.assertTrue(package.native_pack_member_ok(family, "file"), family)
        self.assertFalse(package.native_pack_member_ok("stages./family.toml", "file"))
        self.assertFalse(package.native_pack_member_ok("stages.", "dir"))
        self.assertFalse(package.native_pack_member_ok("stages/../stage.toml", "file"))

    def test_pack_directory_links_are_rejected_without_entering_them(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            outside = root / "outside"
            outside.mkdir()
            (outside / "family.toml").write_bytes(b"x")
            pack = write_native_pack(root / "pack")
            make_junction(pack / "linked", outside)
            with self.assertRaisesRegex(SystemExit, "link or special entry"):
                package.check_native_pack(pack)
            self.assertEqual(
                [e for e in package.walk_entries(pack) if e[0].startswith("linked")],
                [("linked", "other", False)],
            )
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            real = write_native_pack(root / "real")
            make_junction(root / "pack", real)
            with self.assertRaisesRegex(SystemExit, "not a directory"):
                package.check_native_pack(root / "pack")

    def test_pack_flags_are_validated(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            build = self.make_build(root, "linux")
            result = self.run_package(
                build,
                root / "output",
                "--native-shader-pack",
                str(write_native_pack(root / "pack")),
                platform="linux",
            )
            self.assertEqual(result.returncode, 2)
            self.assertIn("supports Windows x64 only", result.stderr)
            (root / "windows").mkdir()
            windows = self.make_build(root / "windows")
            result = self.run_package(
                windows, root / "output", "--native", str(root / "pack")
            )
            self.assertEqual(result.returncode, 2)
            self.assertIn("unrecognized arguments", result.stderr)
            result = self.run_package(
                windows,
                root / "output",
                "--variant",
                "native",
            )
            self.assertIn("invalid choice", result.stderr)
            result = self.run_package(
                windows,
                root / "output",
                "--native-shader-pack",
                str(root / "pack"),
                "--arch",
                "arm64",
            )
            self.assertEqual(result.returncode, 2)
            self.assertIn("supports Windows x64 only", result.stderr)

    def test_default_variant_is_unchanged(self):
        self.assertEqual(
            package.binaries("windows"),
            ["rerevved.exe", "rexruntime.dll", "rexgpu-xenos.dll"],
        )
        self.assertEqual(
            package.binaries("linux"),
            ["rerevved", "librexruntime.so", "librexgpu-xenos.so"],
        )
        self.assertEqual(
            package.binaries("macos"),
            [
                "rerevved",
                "librexruntime.dylib",
                "librexgpu-xenos.dylib",
                "libTracyClient.dylib",
                "vulkan/lib/libvulkan.1.dylib",
                "vulkan/lib/libMoltenVK.dylib",
            ],
        )
        directories, files = package.expected_entries("windows")
        self.assertIn("rexgpu-xenos.dll", files)
        self.assertNotIn("native-shaders", directories)
        self.assertEqual(sorted(files), sorted(WINDOWS_INVENTORY))
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            build = self.make_build(root)
            write_native_pack(build / "native-shaders")
            result = self.run_package(build, root / "output")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(
                [p.name for p in (root / "output").glob("*.zip")],
                [f"rerevved-v{package.read_version()}-windows-x64.zip"],
            )
            self.assertIn("packaged:", result.stdout)
            self.assertFalse(any((root / "output").glob("*native*")))
            archive = next((root / "output").glob("rerevved-v*-windows-x64.zip"))
            self.assertEqual(check(archive, "windows"), [])
            # The default variant keeps accepting a plugin in the build tree.
            (root / "dev").mkdir()
            developer = self.make_build(root / "dev")
            (developer / "CMakeCache.txt").write_text(
                "REREVVED_DEVELOPER:BOOL=ON\n", encoding="ascii"
            )
            result = self.run_package(developer, root / "output2")
            self.assertEqual(result.returncode, 1)
            self.assertIn(
                "is a developer build (REREVVED_DEVELOPER=ON); package a release build",
                result.stderr,
            )


if __name__ == "__main__":
    unittest.main()
