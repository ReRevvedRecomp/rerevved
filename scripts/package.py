"""Build a ReRevved release archive from an explicit file allowlist."""

import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import stat
import subprocess
import sys
import tarfile
import tomllib
import zipfile

from build_keyboard_icons import KEYS as KEYBOARD_ICON_KEYS
from check_pins import LAUNCHER_PLATFORM_HASHES, read_launcher_lock

REPO = pathlib.Path(__file__).resolve().parent.parent

MACOS_LIBRARIES = {
    "librexruntime.dylib": "librexruntime.dylib",
    "librexgpu-xenos.dylib": "librexgpu-xenos.dylib",
    "libTracyClient.dylib": "libTracyClient.dylib",
    "libvulkan.1.dylib": "vulkan/lib/libvulkan.1.dylib",
    "libMoltenVK.dylib": "vulkan/lib/libMoltenVK.dylib",
}
MACOS_ICD = "vulkan/share/vulkan/icd.d/MoltenVK_icd.json"
MACOS_LICENSES = (
    "MOLTENVK-LICENSE.txt",
    "VULKAN-LOADER-LICENSE.txt",
    "TRACY-LICENSE.txt",
    "SPIRV-CROSS-LICENSE.txt",
    "CEREAL-LICENSE.txt",
)

BINARIES = {
    "windows": ["rerevved.exe", "rexruntime.dll", "rexgpu-xenos.dll"],
    "linux": ["rerevved", "librexruntime.so", "librexgpu-xenos.so"],
    "macos": ["rerevved", *MACOS_LIBRARIES.values()],
}

XENOS_PLUGIN = {
    "windows": "rexgpu-xenos.dll",
    "linux": "librexgpu-xenos.so",
    "macos": "librexgpu-xenos.dylib",
}

VARIANTS = ("xenos",)
INVENTORY_VARIANTS = ("xenos", "native")
NATIVE_PLATFORMS = ("windows",)
NATIVE_PACK_DIR = "native-shaders"
NATIVE_PACK_MANIFEST = "pack.toml"
# The pack paths the loader builds: pack.toml, stages/<id>/stage.toml (.cpp:888),
# <name>/family.toml (.cpp:924) and objects/<digest><ext> (.cpp:605), with ids per
# validId (.cpp:559-569). The size bounds are .cpp:455-456, enforced at 587 and 613.
PACK_METADATA_BOUND = 1024 * 1024
PACK_OBJECT_BOUND = 4 * 1024 * 1024
_PACK_ID = re.compile(r"[a-z0-9][a-z0-9._-]{0,63}")
_PACK_OBJECT = re.compile(r"[0-9a-f]{64}\.(?:dxil|spv)")
_PACK_OBJECT_SIGNATURES = {
    ".dxil": ("DXIL", b"DXBC"),
    ".spv": ("SPIR-V", b"\x03\x02\x23\x07"),
}
_PACK_SIGNATURE_SIZE = max(
    len(expected) for _, expected in _PACK_OBJECT_SIGNATURES.values()
)
_GIT_LFS_POINTER = b"version https://git-lfs.github.com/spec/v1"
_WINDOWS_RESERVED = re.compile(r"(?:con|prn|aux|nul|com[1-9]|lpt[1-9])")

FORBIDDEN_SUFFIXES = {".xex", ".xexp", ".iso", ".sve", ".log", ".trace"}

BUNDLED_ASSET_FILES = (
    "default_asset_order.txt",
    "rerevved-logo/asset-pack.toml",
    "rerevved-logo/assets/file-data/GFX_MainMenu_logo.dds",
)

KEYBOARD_ICON_DIR = "button-icons/xelu-light"
KEYBOARD_ICON_FILES = tuple(f"{name}.dds" for name in KEYBOARD_ICON_KEYS)

XELU_NOTICES = ("Readme.txt", "PROVENANCE.md")

CONTROLLER_DB = "gamecontrollerdb.txt"
CONTROLLER_DB_NOTICES = ("LICENSE",)

BUNDLED_MODS = (
    "air-upgrades",
    "canada",
    "cataphracts-defense",
    "chinese-archer-attack",
    "chinese-library-gold",
    "crossbow-archers",
    "founding-militia",
    "hills-production",
    "hoplite-loyalty",
    "jaguar-woodsman",
    "keshik-movement",
    "mongol-horseback",
    "naval-warfare",
    "stonehenge-religion",
)
MOD_FILES = ("mod.toml", "main.lua")
MODS_WITH_ASSETS = ("air-upgrades", "naval-warfare")
MOD_ASSET_DIR = "content"
MOD_ASSET_FILE = "dlc.fpk"

BUNDLED_MAPS = (
    "rerevved-landmasses",
    "rerevved-islands",
    "rerevved-inland-water",
    "rerevved-matchups",
    "rerevved-climates",
    "rerevved-real-world",
)
MAP_MANIFEST = "asset-pack.toml"
MAP_ARCHIVE = "assets/map-pack/dlc.fpk"
MAP_FILES = (MAP_MANIFEST, MAP_ARCHIVE)

DLC_README = "dlc/README.txt"

LAUNCHER_LOCK = REPO / "rerevved-launcher.lock.json"
LAUNCHER_EXE = "rerevved-launcher.exe"
LAUNCHER_BINARY = "rerevved-launcher"
LAUNCHER_LICENSES = "licenses/rerevved-launcher-licenses.txt"
LAUNCHER_FILES = ((LAUNCHER_EXE, "sha256"), (LAUNCHER_LICENSES, "licenses_sha256"))

RELEASE_MANIFEST = "rerevved-release.json"
LAUNCHER_MANIFEST = "recomplauncher.json"
LAUNCHER_PROFILE = {
    "format": 1,
    "name": "ReRevved",
    "repo": "ReRevvedRecomp/rerevved",
    "start": {"program": ["rerevved.exe", "rerevved"]},
}
RELEASE_TAG_URL = "https://github.com/ReRevvedRecomp/rerevved/releases/tag/v{version}"
RELEASE_NOTES = REPO / "docs" / "release-notes"


def launcher_hash_key(platform):
    """Return the lock hash key for a platform's launcher asset."""
    return "sha256" if platform == "windows" else LAUNCHER_PLATFORM_HASHES[platform]


def launcher_files(platform):
    """Return (archive path, lock hash key) pairs for a platform launcher."""
    binary = LAUNCHER_EXE if platform == "windows" else LAUNCHER_BINARY
    return (
        (binary, launcher_hash_key(platform)),
        (LAUNCHER_LICENSES, "licenses_sha256"),
    )


def binaries(platform, variant="xenos"):
    if variant not in INVENTORY_VARIANTS:
        raise ValueError(f"unknown variant: {variant}")
    if variant == "native":
        return [b for b in BINARIES[platform] if b != XENOS_PLUGIN[platform]]
    return BINARIES[platform]


def valid_pack_id(name):
    """The loader's id rule, minus names Windows cannot extract faithfully."""
    return bool(
        _PACK_ID.fullmatch(name)
        and ".." not in name
        and not name.endswith(".")
        and not _WINDOWS_RESERVED.fullmatch(name.split(".", 1)[0])
    )


def is_plugin_name(name):
    """Whether a path's final component names a Xenos plugin on Windows.

    Windows ignores case, trailing dots and spaces and an alternate data stream.
    """
    base = name.rsplit("/", 1)[-1].split(":", 1)[0].rstrip(" .").casefold()
    return base in {plugin.casefold() for plugin in XENOS_PLUGIN.values()}


def is_pack_object(relative):
    return relative.startswith("objects/") and bool(
        _PACK_OBJECT.fullmatch(relative[len("objects/") :])
    )


def is_pack_manifest(relative):
    return relative == NATIVE_PACK_MANIFEST or relative.endswith(
        ("/stage.toml", "/family.toml")
    )


def native_pack_member_ok(relative, kind):
    """The layout rule: pack.toml, stage.toml per stage id, objects by digest, family.toml per name.

    A family name is any valid id, so objects/family.toml and stages/family.toml
    are family paths. Directories are those leading to such files.
    """
    parts = relative.split("/")
    if kind == "dir":
        if len(parts) == 1:
            return valid_pack_id(parts[0])
        return len(parts) == 2 and parts[0] == "stages" and valid_pack_id(parts[1])
    if relative == NATIVE_PACK_MANIFEST or is_pack_object(relative):
        return True
    if len(parts) == 3:
        return (
            parts[0] == "stages"
            and valid_pack_id(parts[1])
            and parts[2] == "stage.toml"
        )
    return len(parts) == 2 and valid_pack_id(parts[0]) and parts[1] == "family.toml"


def pack_file_problem(name, stream):
    """Stream one pack file: bounded, hashed, and in the approved format.

    Pack manifests must parse as UTF-8 TOML; objects are checked by signature.
    """
    object_file = is_pack_object(name)
    limit = PACK_OBJECT_BOUND if object_file else PACK_METADATA_BOUND
    hasher, size = hashlib.sha256(), 0
    signature = b""
    kept = [] if is_pack_manifest(name) else None
    while True:
        chunk = stream.read(min(65536, limit + 1 - size))
        if not chunk:
            break
        size += len(chunk)
        if size > limit:
            return f"over the size bound: {name}"
        if object_file:
            hasher.update(chunk)
            signature += chunk[: _PACK_SIGNATURE_SIZE - len(signature)]
        if kept is not None:
            kept.append(chunk)
    if not size:
        return f"empty file: {name}"
    if object_file and hasher.hexdigest() != name.split("/")[1].split(".")[0]:
        return f"object does not match its SHA-256: {name}"
    if object_file:
        extension = "." + name.rsplit(".", 1)[1]
        label, expected = _PACK_OBJECT_SIGNATURES[extension]
        if not signature.startswith(expected):
            return f"object has invalid {label} signature: {name}"
    if kept is not None:
        data = b"".join(kept)
        if data.lstrip().startswith(_GIT_LFS_POINTER):
            return f"Git LFS pointer: {name}"
        try:
            tomllib.loads(data.decode("utf-8"))
        except (UnicodeDecodeError, tomllib.TOMLDecodeError):
            return f"invalid TOML: {name}"
    return None


def native_pack_content_problems(files, opener):
    """pack_file_problem over pack-relative files; opener(name) returns a binary stream.

    Everything else about a pack (keys, versions, digests, references) is the
    loader's own check when the game starts.
    """
    problems = []
    for name in sorted(files):
        with opener(name) as stream:
            problem = pack_file_problem(name, stream)
        if problem:
            problems.append(problem)
    if NATIVE_PACK_MANIFEST not in files:
        problems.append(f"missing file: {NATIVE_PACK_MANIFEST}")
    return problems


def walk_entries(root):
    """List (relative name, kind, executable) below root without entering links.

    Links, junctions, dangling links and special files have kind other.
    """
    entries = []

    def visit(directory, prefix):
        for item in sorted(directory.iterdir()):
            name = prefix + item.name
            if is_link(item):
                entries.append((name, "other", False))
                continue
            mode = item.lstat().st_mode
            if stat.S_ISDIR(mode):
                entries.append((name, "dir", False))
                visit(item, name + "/")
            elif stat.S_ISREG(mode):
                entries.append((name, "file", bool(mode & 0o111)))
            else:
                entries.append((name, "other", False))

    visit(root, "")
    return entries


def expected_entries(platform, variant="xenos", launcher=False, native_pack=False):
    """Return the (directories, files) an archive holds, relative to its root.

    native_pack adds the manifest of the variable-size native-shaders tree;
    native_pack_member_ok vets the rest. launcher says whether a Windows
    archive carries the pinned launcher.
    """
    if variant not in INVENTORY_VARIANTS:
        raise ValueError(f"unknown variant: {variant}")
    if variant == "native" and platform not in NATIVE_PLATFORMS:
        raise ValueError(f"the native variant does not support {platform}")
    if native_pack and variant != "xenos":
        raise ValueError("the native shader pack requires the normal package")
    if native_pack and platform not in NATIVE_PLATFORMS:
        raise ValueError("the native shader pack is Windows-only")
    files = set(binaries(platform, variant))
    files |= {"README.txt", "LICENSE.txt", "licenses/REXGLUE-LICENSE.txt"}
    if platform == "windows":
        files |= {
            "rexglue.exe",
            "ONLINE.txt",
            "host-online.cmd",
            "host-online.ps1",
            "host-manual.cmd",
        }
        if launcher:
            files |= {name for name, _ in launcher_files(platform)}
    elif launcher:
        files |= {name for name, _ in launcher_files(platform)}
    if platform == "macos":
        files |= {MACOS_ICD, *(f"licenses/{name}" for name in MACOS_LICENSES)}
    files |= {f"asset-overrides/{name}" for name in BUNDLED_ASSET_FILES}
    files |= {f"{KEYBOARD_ICON_DIR}/{name}" for name in KEYBOARD_ICON_FILES}
    files |= {f"licenses/xelu-prompts-{name}" for name in XELU_NOTICES}
    files.add(CONTROLLER_DB)
    files |= {f"licenses/sdl-gamecontrollerdb-{name}" for name in CONTROLLER_DB_NOTICES}
    for package_id in BUNDLED_MODS:
        files |= {f"mods/{package_id}/{name}" for name in mod_files(package_id)}
    for map_id in BUNDLED_MAPS:
        files |= {f"maps/{map_id}/{name}" for name in MAP_FILES}
    files.add(DLC_README)
    files |= {RELEASE_MANIFEST, LAUNCHER_MANIFEST}
    if variant == "native" or native_pack:
        files.add(f"{NATIVE_PACK_DIR}/{NATIVE_PACK_MANIFEST}")
    directories = {"game"}
    for name in files:
        directories |= {str(parent) for parent in pathlib.PurePosixPath(name).parents}
    directories.discard(".")
    return directories, files


def read_version():
    text = (REPO / "CMakeLists.txt").read_text(encoding="ascii")
    match = re.search(r"^project\(rerevved VERSION (\d+\.\d+\.\d+) ", text, re.M)
    if not match:
        raise SystemExit("error: project version not found in CMakeLists.txt")
    return match.group(1)


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    default_platform = {
        "win32": "windows",
        "darwin": "macos",
    }.get(sys.platform, "linux")
    default_build = {
        "windows": "out/build/win-amd64-release",
        "linux": "out/build/linux-amd64-release",
        "macos": "out/build/mac-arm64-release",
    }
    parser.add_argument(
        "--platform", choices=("windows", "linux", "macos"), default=default_platform
    )
    parser.add_argument("--arch", default=None)
    parser.add_argument(
        "--macos-licenses", type=pathlib.Path, help="pinned macOS dependency notices"
    )
    parser.add_argument("--build-dir", type=pathlib.Path, default=None)
    parser.add_argument("--out-dir", type=pathlib.Path, default=REPO / "out")
    parser.add_argument(
        "--sdk-bin", type=pathlib.Path, help="SDK bin directory containing rexglue.exe"
    )
    parser.add_argument(
        "--launcher-exe",
        type=pathlib.Path,
        help="rerevved-launcher.exe of the release pinned in rerevved-launcher.lock.json",
    )
    parser.add_argument(
        "--launcher-binary",
        type=pathlib.Path,
        help="flat rerevved-launcher asset of the pinned launcher release",
    )
    parser.add_argument(
        "--launcher-licenses",
        type=pathlib.Path,
        help="rerevved-launcher-licenses.txt of the same launcher release",
    )
    parser.add_argument(
        "--mods-dir",
        type=pathlib.Path,
        required=True,
        help="assembled bundled mods from scripts/assemble_mods.py",
    )
    parser.add_argument(
        "--maps-dir",
        type=pathlib.Path,
        required=True,
        help="bundled map packs assembled by scripts/assemble_mods.py",
    )
    parser.add_argument(
        "--variant",
        choices=VARIANTS,
        default="xenos",
        help="retained for local compatibility; all packages retain Xenos",
    )
    parser.add_argument(
        "--native-shader-pack",
        type=pathlib.Path,
        help="approved native shader pack directory for Windows x64",
    )
    args = parser.parse_args()
    args.arch = args.arch or ("arm64" if args.platform == "macos" else "x64")
    if args.native_shader_pack is not None and (
        args.platform not in NATIVE_PLATFORMS or args.arch != "x64"
    ):
        parser.error("--native-shader-pack supports Windows x64 only")
    if args.platform == "macos" and args.arch != "arm64":
        parser.error("macOS packages support arm64 only")
    if args.platform == "macos" and args.macos_licenses is None:
        parser.error("macOS packages require --macos-licenses")
    if args.build_dir is None:
        args.build_dir = REPO / default_build[args.platform]
    args.launcher_lock, problems = read_launcher_lock(LAUNCHER_LOCK)
    if problems:
        parser.error("; ".join(problems))
    if args.launcher_exe is not None and args.launcher_binary is not None:
        parser.error("--launcher-exe and --launcher-binary are mutually exclusive")
    if args.platform == "windows" and args.launcher_binary is not None:
        parser.error("--launcher-binary applies to Linux and macOS packages only")
    if args.platform != "windows" and args.launcher_exe is not None:
        parser.error("--launcher-exe applies to Windows packages only")
    launcher_source = args.launcher_exe or args.launcher_binary
    given = (launcher_source, args.launcher_licenses)
    if any(path is not None for path in given):
        if args.launcher_lock is None:
            parser.error(
                "the launcher options need a launcher pinned in rerevved-launcher.lock.json"
            )
        if None in given:
            parser.error("the launcher binary and --launcher-licenses go together")
        if launcher_hash_key(args.platform) not in args.launcher_lock:
            parser.error(
                f"the launcher lock has no {launcher_hash_key(args.platform)} for {args.platform}"
            )
    elif args.platform == "windows" and args.launcher_lock is not None:
        parser.error(
            "Windows packages require --launcher-exe and --launcher-licenses: "
            "a launcher is pinned"
        )
    elif (
        args.platform != "windows"
        and args.launcher_lock is not None
        and launcher_hash_key(args.platform) in args.launcher_lock
    ):
        parser.error(
            f"{args.platform} packages require --launcher-binary and "
            "--launcher-licenses: a launcher is pinned"
        )
    return args


def find_rexglue(build_dir, sdk_bin):
    if sdk_bin is not None:
        source = sdk_bin / "rexglue.exe"
        if source.is_file():
            return source
        raise SystemExit(f"error: --sdk-bin has no rexglue.exe: {sdk_bin}")

    source = build_dir / "rexglue.exe"
    if source.is_file():
        return source
    cache = build_dir / "CMakeCache.txt"
    if cache.is_file():
        match = re.search(
            r"^rexglue_DIR:[^=]+=([^\r\n]+)$",
            cache.read_text(encoding="utf-8"),
            re.M,
        )
        if match:
            source = pathlib.Path(match.group(1)) / "../../../bin/rexglue.exe"
            if source.is_file():
                return source.resolve()
    raise SystemExit(
        "error: Windows package needs rexglue.exe in the build directory or the "
        "SDK install recorded by CMakeCache.txt (rexglue_DIR); "
        "use --sdk-bin <matching-sdk>/bin"
    )


def reject_developer_build(build_dir):
    """Refuse a build directory configured with REREVVED_DEVELOPER, which holds recorders."""
    cache = build_dir / "CMakeCache.txt"
    if not cache.is_file():
        return
    match = re.search(
        r"^REREVVED_DEVELOPER:[A-Z]+=([^\r\n]*)$",
        cache.read_text(encoding="utf-8"),
        re.M,
    )
    # CMake treats every value except its false constants as true.
    value = match.group(1) if match else ""
    if not (
        re.fullmatch(r"(?i)|0|off|no|false|n|ignore", value)
        or re.fullmatch(r"NOTFOUND|.*-NOTFOUND", value)
    ):
        raise SystemExit(
            f"error: {build_dir} is a developer build (REREVVED_DEVELOPER=ON); "
            "package a release build"
        )


def is_link(path):
    # Junctions are not symlinks to pathlib on Python 3.11.
    attributes = getattr(path.lstat(), "st_file_attributes", 0)
    return path.is_symlink() or bool(attributes & 0x400)


CANADA_VOICE_CODES = (
    1,
    10,
    20,
    100,
    120,
    500,
    510,
    600,
    700,
    710,
    800,
    810,
    900,
    910,
    1000,
    1010,
    1100,
    1110,
    1200,
    1220,
)


def mod_files(package_id):
    if package_id == "canada":
        return (
            "mod.toml",
            "civilization.toml",
            "rules.lua",
            "content/dlc.fpk",
            "icon.dds",
            "leader.dds",
            "leader_large.dds",
            "achievement_win.dds",
            "music.mp3",
            "music_short.mp3",
            *(f"voice/can92vox{code}.mp3" for code in CANADA_VOICE_CODES),
        )
    if package_id in MODS_WITH_ASSETS:
        return (*MOD_FILES, f"{MOD_ASSET_DIR}/{MOD_ASSET_FILE}")
    return MOD_FILES


def check_mod(source, package_id):
    """Reject anything but a Lua package with the expected identity."""
    if is_link(source) or not source.is_dir():
        raise SystemExit(f"error: bundled mod is not a plain directory: {source}")
    expected = {pathlib.PurePosixPath(name) for name in mod_files(package_id)}
    for path in source.rglob("*"):
        relative = pathlib.PurePosixPath(path.relative_to(source).as_posix())
        is_file = relative in expected and path.is_file()
        is_parent = any(relative in name.parents for name in expected) and path.is_dir()
        if is_link(path) or not (is_file or is_parent):
            raise SystemExit(f"error: unexpected entry in bundled mod: {path}")
    for name in mod_files(package_id):
        if not (source / name).is_file():
            raise SystemExit(f"error: bundled mod {package_id} lacks {name}")
    # The SDK loads source text only; reject precompiled chunks and binaries.
    entry = "rules.lua" if package_id == "canada" else "main.lua"
    script = (source / entry).read_bytes()
    if script.startswith(b"\x1bLua") or b"\0" in script:
        raise SystemExit(f"error: bundled mod {package_id} {entry} is not text")
    manifest = tomllib.loads((source / "mod.toml").read_text(encoding="utf-8"))
    if package_id == "canada" and manifest.get("content") != {
        "kind": "civilization",
        "definition": "civilization.toml",
    }:
        raise SystemExit("error: Canada must declare a civilization definition")
    mod = manifest.get("mod", {})
    payload = manifest.get("payload", {})
    if (
        manifest.get("manifest_version") != 2
        or mod.get("id") != package_id
        or payload.get("kind") != "lua"
        or payload.get("entry") != entry
        or payload.get("api") != "rerevved.rules"
    ):
        raise SystemExit(f"error: bundled mod {package_id} is not a Lua rules package")


def check_mods(mods_dir):
    if not mods_dir.exists() or is_link(mods_dir) or not mods_dir.is_dir():
        raise SystemExit(f"error: --mods-dir is not a directory: {mods_dir}")
    found = sorted(path.name for path in mods_dir.iterdir())
    if found != sorted(BUNDLED_MODS):
        raise SystemExit(
            "error: --mods-dir must contain exactly the bundled mods: "
            + ", ".join(BUNDLED_MODS)
        )
    for package_id in BUNDLED_MODS:
        check_mod(mods_dir / package_id, package_id)


def check_map(source, map_id):
    """Reject anything but the manifest and DLC archive of a map pack."""
    layout = {
        "": ("asset-pack.toml", "assets"),
        "assets": ("map-pack",),
        "assets/map-pack": ("dlc.fpk",),
    }
    for relative, names in layout.items():
        directory = source / relative
        if (
            not directory.is_dir()
            or is_link(directory)
            or sorted(path.name for path in directory.iterdir()) != sorted(names)
        ):
            raise SystemExit(f"error: bundled map {map_id} has unexpected entries")
    for name in MAP_FILES:
        if not (source / name).is_file() or is_link(source / name):
            raise SystemExit(f"error: bundled map {map_id} lacks plain file {name}")
    if not (source / MAP_ARCHIVE).stat().st_size:
        raise SystemExit(f"error: bundled map {map_id} {MAP_ARCHIVE} is empty")


def check_maps(maps_dir):
    if not maps_dir.exists() or is_link(maps_dir) or not maps_dir.is_dir():
        raise SystemExit(f"error: --maps-dir is not a directory: {maps_dir}")
    found = sorted(path.name for path in maps_dir.iterdir())
    if found != sorted(BUNDLED_MAPS):
        raise SystemExit(
            "error: --maps-dir must contain exactly the bundled maps: "
            + ", ".join(BUNDLED_MAPS)
        )
    for map_id in BUNDLED_MAPS:
        check_map(maps_dir / map_id, map_id)


def check_native_pack(pack_dir):
    """Apply the native pack contract to a directory: layout, no links, file contents."""
    if not pack_dir.exists() or is_link(pack_dir) or not pack_dir.is_dir():
        raise SystemExit(f"error: --native-shader-pack is not a directory: {pack_dir}")
    files = set()
    for name, kind, _ in walk_entries(pack_dir):
        if kind == "other":
            raise SystemExit(
                f"error: link or special entry in native shader pack: {name}"
            )
        if not native_pack_member_ok(name, kind):
            raise SystemExit(f"error: unexpected entry in native shader pack: {name}")
        if kind == "file":
            files.add(name)
    problems = native_pack_content_problems(
        files, lambda name: (pack_dir / name).open("rb")
    )
    if problems:
        raise SystemExit(f"error: native shader pack: {problems[0]}")


def copy_native_pack(pack_dir, destination):
    """Copy a pack file by file. The caller checks the staged copy, which is authoritative."""
    destination.mkdir()
    for name, kind, _ in walk_entries(pack_dir):
        if kind == "dir":
            (destination / name).mkdir()
        elif kind == "file":
            shutil.copyfile(pack_dir / name, destination / name)
        else:
            raise SystemExit(
                f"error: link or special entry in native shader pack: {name}"
            )


def reject_native_pack_overlap(pack_dir, out_dir):
    """The pack must not sit inside the output directory, nor the output inside the pack."""
    pack, out = pack_dir.resolve(), out_dir.resolve()
    if pack == out or pack.is_relative_to(out) or out.is_relative_to(pack):
        raise SystemExit(
            f"error: --native-shader-pack overlaps the output directory: {pack_dir}"
        )


def macos_tool(*command):
    try:
        return subprocess.check_output(command, text=True, stderr=subprocess.STDOUT)
    except subprocess.CalledProcessError as error:
        raise SystemExit(f"error: {command[0]} failed:\n{error.output}") from error


def macos_dependencies(path):
    # A dylib's first entry is its own LC_ID_DYLIB, not a dependency.
    lines = macos_tool("otool", "-L", str(path)).splitlines()
    return [
        line.strip().split(" (", 1)[0]
        for line in lines[2 if path.suffix == ".dylib" else 1 :]
    ]


def macos_rpaths(path):
    commands = macos_tool("otool", "-l", str(path))
    return re.findall(
        r"cmd LC_RPATH\s+cmdsize \d+\s+path (.*?) \(offset \d+\)", commands
    )


def macos_system_library(name):
    return name.startswith(("/usr/lib/", "/System/Library/"))


def check_macos_linkage(root):
    """Check every packaged Mach-O, including the runtime-loaded Vulkan stack."""
    root = root.resolve()
    allowed = {root / name for name in MACOS_LIBRARIES.values()}
    for relative in BINARIES["macos"]:
        path = root / relative
        if macos_tool("lipo", "-archs", str(path)).strip() != "arm64":
            raise SystemExit(f"error: expected arm64 Mach-O: {relative}")
        commands = macos_tool("otool", "-l", str(path))
        minimums = re.findall(r"^\s*minos (\d+(?:\.\d+)+)", commands, re.M)
        minimums += re.findall(
            r"cmd LC_VERSION_MIN_MACOSX\s+cmdsize \d+\s+version (\d+(?:\.\d+)+)",
            commands,
        )
        if not minimums or any(
            tuple(map(int, version.split("."))) > (13, 3, 0) for version in minimums
        ):
            raise SystemExit(f"error: macOS deployment target exceeds 13.3: {relative}")
        if macos_rpaths(path) != ["@loader_path"]:
            raise SystemExit(f"error: nonportable RPATH in {relative}")
        for dependency in macos_dependencies(path):
            if macos_system_library(dependency):
                continue
            if not dependency.startswith("@loader_path/"):
                raise SystemExit(
                    f"error: external dependency in {relative}: {dependency}"
                )
            resolved = (
                path.parent / dependency.removeprefix("@loader_path/")
            ).resolve()
            if resolved not in allowed or not resolved.is_file():
                raise SystemExit(f"error: missing package dependency: {dependency}")
        macos_tool("codesign", "--verify", "--strict", str(path))
    icd = json.loads((root / MACOS_ICD).read_text(encoding="utf-8"))
    if icd.get("ICD", {}).get("library_path") != "../../../lib/libMoltenVK.dylib":
        raise SystemExit("error: MoltenVK ICD must use the packaged relative library")


def prepare_macos_runtime(stage):
    """Relocate before signing so signatures cover the final bytes."""
    for relative in BINARIES["macos"]:
        path = stage / relative
        path.chmod(0o755)
        for dependency in macos_dependencies(path):
            if macos_system_library(dependency):
                continue
            target = MACOS_LIBRARIES.get(pathlib.PurePosixPath(dependency).name)
            if target is None:
                raise SystemExit(f"error: unbundled macOS dependency: {dependency}")
            loader_relative = pathlib.Path(
                os.path.relpath(stage / target, path.parent)
            ).as_posix()
            macos_tool(
                "install_name_tool",
                "-change",
                dependency,
                f"@loader_path/{loader_relative}",
                str(path),
            )
        if path.suffix == ".dylib":
            macos_tool("install_name_tool", "-id", f"@rpath/{path.name}", str(path))
        for rpath in dict.fromkeys(macos_rpaths(path)):
            macos_tool("install_name_tool", "-delete_rpath", rpath, str(path))
        macos_tool("install_name_tool", "-add_rpath", "@loader_path", str(path))
    for relative in [*MACOS_LIBRARIES.values(), "rerevved"]:
        macos_tool(
            "codesign",
            "--force",
            "--sign",
            "-",
            "--timestamp=none",
            str(stage / relative),
        )
    check_macos_linkage(stage)


def sha256_of(path):
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def check_launcher(args):
    """Require the launcher to match the lock, or say that none ships."""
    source = args.launcher_exe or args.launcher_binary
    if source is None:
        name = LAUNCHER_EXE if args.platform == "windows" else LAUNCHER_BINARY
        if args.launcher_lock is None:
            print(f"no {LAUNCHER_LOCK.name}: packaging without {name}")
        elif launcher_hash_key(args.platform) not in args.launcher_lock:
            print(
                f"no {launcher_hash_key(args.platform)} in {LAUNCHER_LOCK.name}: "
                f"packaging without {LAUNCHER_BINARY}"
            )
        return
    for option, path, (name, key) in zip(
        (
            "--launcher-exe" if args.platform == "windows" else "--launcher-binary",
            "--launcher-licenses",
        ),
        (source, args.launcher_licenses),
        launcher_files(args.platform),
    ):
        if not path.is_file():
            raise SystemExit(f"error: {option} is not a file: {path}")
        require_locked_hash(path, args.launcher_lock, name, key)


def require_locked_hash(path, lock, name, key):
    actual = sha256_of(path)
    if actual != lock[key]:
        raise SystemExit(
            f"error: {name} sha256 {actual} does not match "
            f"{LAUNCHER_LOCK.name} {key} {lock[key]}"
        )


def check_launcher_entry(files, lock, platform="windows"):
    """The manifest lists the launcher files exactly when pinned, with the locked hashes."""
    for name, key in launcher_files(platform):
        entries = [entry for entry in files if entry["path"] == name]
        if lock is None:
            if entries:
                raise SystemExit(f"error: unpinned {name} is staged")
            continue
        if len(entries) != 1:
            raise SystemExit(f"error: {name} is not in the release manifest")
        if entries[0]["sha256"] != lock[key]:
            raise SystemExit(
                f"error: manifest sha256 of {name} does not match {LAUNCHER_LOCK.name}"
            )


def read_notes(version):
    path = RELEASE_NOTES / f"{version}.md"
    if not path.is_file():
        return None
    text = path.read_text(encoding="utf-8").replace("\r\n", "\n").strip()
    return text or None


def write_json(path, data):
    # Bytes, not text mode, so Windows writes the same LF bytes that are hashed.
    path.write_bytes((json.dumps(data, indent=2) + "\n").encode("ascii"))


def release_files(stage):
    """List the staged regular files; tar would store a symlink as a link."""
    entries = []
    for path in sorted(stage.rglob("*")):
        if path.is_symlink():
            raise SystemExit(f"error: staged symlink: {path}")
        if not path.is_file():
            continue
        relative = path.relative_to(stage).as_posix()
        if relative != RELEASE_MANIFEST:
            entries.append(
                {
                    "path": relative,
                    "size": path.stat().st_size,
                    "sha256": sha256_of(path),
                }
            )
    return sorted(entries, key=lambda entry: entry["path"])


def main():
    args = parse_args()
    version = read_version()
    reject_developer_build(args.build_dir)
    name = f"rerevved-v{version}-{args.platform}-{args.arch}"
    online = args.platform == "windows"
    if online:
        rexglue = find_rexglue(args.build_dir, args.sdk_bin)
    check_launcher(args)
    check_mods(args.mods_dir)
    check_maps(args.maps_dir)
    if args.native_shader_pack is not None:
        check_native_pack(args.native_shader_pack)
        reject_native_pack_overlap(args.native_shader_pack, args.out_dir)

    stage = args.out_dir / "pkg" / name
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True)

    missing = []
    for binary in binaries(args.platform):
        source = args.build_dir / binary
        if not source.is_file():
            missing.append(str(source))
            continue
        if args.platform == "macos":
            (stage / binary).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, stage / binary)
    if missing:
        raise SystemExit("error: missing release binaries:\n  " + "\n  ".join(missing))

    readme = "README-macos.txt" if args.platform == "macos" else "README.txt"
    shutil.copy2(REPO / "scripts" / "packaging" / readme, stage / "README.txt")
    if online:
        shutil.copy2(rexglue, stage / "rexglue.exe")
        for filename in (
            "ONLINE.txt",
            "host-online.cmd",
            "host-online.ps1",
            "host-manual.cmd",
        ):
            shutil.copy2(REPO / "scripts" / "packaging" / filename, stage / filename)
        if args.launcher_exe is not None:
            shutil.copy2(args.launcher_exe, stage / LAUNCHER_EXE)
            # The manifest must describe the bytes that ship, not the source file.
            require_locked_hash(
                stage / LAUNCHER_EXE, args.launcher_lock, LAUNCHER_EXE, "sha256"
            )
    elif args.launcher_binary is not None:
        shutil.copy2(args.launcher_binary, stage / LAUNCHER_BINARY)
        (stage / LAUNCHER_BINARY).chmod(0o755)
        require_locked_hash(
            stage / LAUNCHER_BINARY,
            args.launcher_lock,
            LAUNCHER_BINARY,
            launcher_hash_key(args.platform),
        )
    shutil.copy2(REPO / "LICENSE", stage / "LICENSE.txt")

    licenses = stage / "licenses"
    licenses.mkdir()
    shutil.copy2(REPO / "REXGLUE-LICENSE.txt", licenses / "REXGLUE-LICENSE.txt")
    if args.launcher_licenses is not None:
        shutil.copy2(args.launcher_licenses, stage / LAUNCHER_LICENSES)
        require_locked_hash(
            stage / LAUNCHER_LICENSES,
            args.launcher_lock,
            LAUNCHER_LICENSES,
            "licenses_sha256",
        )

    if args.platform == "macos":
        for filename in MACOS_LICENSES:
            source = args.macos_licenses / filename
            if not source.is_file():
                raise SystemExit(f"error: missing macOS license: {source}")
            shutil.copy2(source, licenses / filename)
        source = args.build_dir / MACOS_ICD
        destination = stage / MACOS_ICD
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, destination)
        prepare_macos_runtime(stage)

    if args.native_shader_pack is not None:
        copy_native_pack(args.native_shader_pack, stage / NATIVE_PACK_DIR)
        check_native_pack(stage / NATIVE_PACK_DIR)

    (stage / "game").mkdir()

    bundled_assets = stage / "asset-overrides"
    for relative in BUNDLED_ASSET_FILES:
        source = REPO / "assets" / "asset-overrides" / relative
        if not source.is_file():
            raise SystemExit(f"error: missing bundled asset file: {source}")
        destination = bundled_assets / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, destination)

    keyboard_icons = stage / KEYBOARD_ICON_DIR
    keyboard_icons.mkdir(parents=True)
    for filename in KEYBOARD_ICON_FILES:
        source = REPO / "assets" / KEYBOARD_ICON_DIR / filename
        if not source.is_file():
            raise SystemExit(f"error: missing keyboard icon: {source}")
        shutil.copy2(source, keyboard_icons / filename)
    for filename in XELU_NOTICES:
        source = REPO / "thirdparty" / "xelu-prompts" / filename
        if not source.is_file():
            raise SystemExit(f"error: missing Xelu notice: {source}")
        shutil.copy2(source, licenses / f"xelu-prompts-{filename}")
    controller_db = REPO / "thirdparty" / "sdl-gamecontrollerdb"
    for filename in (CONTROLLER_DB, *CONTROLLER_DB_NOTICES):
        if not (controller_db / filename).is_file():
            raise SystemExit(
                f"error: missing controller mapping file: {controller_db / filename}"
            )
    shutil.copy2(controller_db / CONTROLLER_DB, stage / CONTROLLER_DB)
    for filename in CONTROLLER_DB_NOTICES:
        shutil.copy2(
            controller_db / filename, licenses / f"sdl-gamecontrollerdb-{filename}"
        )

    for package_id in BUNDLED_MODS:
        shutil.copytree(args.mods_dir / package_id, stage / "mods" / package_id)

    for map_id in BUNDLED_MAPS:
        shutil.copytree(args.maps_dir / map_id, stage / "maps" / map_id)

    (stage / DLC_README).parent.mkdir()
    shutil.copy2(REPO / "scripts" / "packaging" / "DLC-README.txt", stage / DLC_README)

    for staged in stage.rglob("*"):
        if staged.suffix.lower() in FORBIDDEN_SUFFIXES:
            raise SystemExit(f"error: forbidden file staged: {staged}")

    write_json(stage / LAUNCHER_MANIFEST, LAUNCHER_PROFILE)
    files = release_files(stage)
    launcher_lock = None
    if (
        args.launcher_lock is not None
        and launcher_hash_key(args.platform) in args.launcher_lock
    ):
        launcher_lock = args.launcher_lock
    check_launcher_entry(files, launcher_lock, args.platform)
    manifest = {
        "schema": 1,
        "version": version,
        "platform": f"{args.platform}-{args.arch}",
        "files": files,
    }
    write_json(stage / RELEASE_MANIFEST, manifest)

    args.out_dir.mkdir(parents=True, exist_ok=True)
    if args.platform == "windows":
        archive_path = args.out_dir / f"{name}.zip"
        with zipfile.ZipFile(archive_path, "w", zipfile.ZIP_DEFLATED) as archive:
            for path in sorted(stage.rglob("*")):
                relative = f"{name}/{path.relative_to(stage).as_posix()}"
                if path.is_dir():
                    if not any(path.iterdir()):
                        archive.writestr(relative + "/", "")
                else:
                    archive.write(path, relative)
    else:
        archive_path = args.out_dir / f"{name}.tar.gz"

        def executable_filter(info):
            relative = info.name.removeprefix(name + "/")
            if relative in {binaries(args.platform)[0], LAUNCHER_BINARY}:
                info.mode = 0o755
            return info

        with tarfile.open(archive_path, "w:gz") as archive:
            archive.add(stage, arcname=name, filter=executable_filter)

    asset = {key: value for key, value in manifest.items() if key != "files"}
    asset["archive"] = {
        "name": archive_path.name,
        "size": archive_path.stat().st_size,
        "sha256": sha256_of(archive_path),
    }
    asset["root"] = name
    asset["notes_url"] = RELEASE_TAG_URL.format(version=version)
    notes = read_notes(version)
    if notes is not None:
        asset["notes"] = notes
    asset["files"] = manifest["files"]
    asset_path = args.out_dir / f"rerevved-release-{args.platform}-{args.arch}.json"
    write_json(asset_path, asset)

    print(f"packaged: {archive_path}")
    print(f"asset manifest: {asset_path}")


if __name__ == "__main__":
    main()
