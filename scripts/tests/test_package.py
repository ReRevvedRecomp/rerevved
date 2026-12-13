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
        package = root / package_id
        package.mkdir(parents=True)
        (package / "mod.toml").write_text(
            "manifest_version = 2\n\n[mod]\n"
            f'id = "{package_id}"\nname = "{package_id}"\nversion = "1.0"\n\n'
            f'[payload]\nkind = "{kind}"\nentry = "main.lua"\n'
            'api = "rerevved.rules"\napi_version = 1\n',
            encoding="ascii",
        )
        (package / "main.lua").write_text("return {}\n", encoding="ascii")
        if package_id in MODS_WITH_ASSETS:
            (package / "content").mkdir()
            (package / "content" / "dlc.fpk").write_bytes(b"fpk")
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
            self.assertNotIn("rerevved-launcher", out)
            archive_path = next((root / "output").glob("*.tar.gz"))
            with tarfile.open(archive_path) as archive:
                self.assertFalse(
                    [
                        m.name
                        for m in archive.getmembers()
                        if m.name.endswith("rerevved-launcher.exe")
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
        first = next(mod for mod in BUNDLED_MODS if mod not in MODS_WITH_ASSETS)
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
        # A lock pins the Windows launcher only; a macOS package ignores it.
        lock_path = root / "rerevved-launcher.lock.json"
        if pinned:
            lock = {
                "repository": "https://github.com/ReRevvedRecomp/rerevved-launcher",
                "version": "1.2.3",
                "sha256": "0" * 64,
                "licenses_sha256": "0" * 64,
            }
            lock_path.write_text(json.dumps(lock), encoding="ascii")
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
        self.assertEqual(set(members), package.expected_entries("macos")[1])
        self.assertIn(b"not notarized", members["README.txt"])
        for filename in package.MACOS_LICENSES:
            self.assertEqual(members["licenses/" + filename], filename.encode("ascii"))
        self.assertNotIn("rerevved-launcher.exe", members)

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


if __name__ == "__main__":
    unittest.main()
