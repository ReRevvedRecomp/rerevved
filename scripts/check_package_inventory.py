"""Check a release archive against the allowlisted inventory."""

import argparse
import os
import pathlib
import re
import stat
import sys
import tarfile
import zipfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import package as package_module  # noqa: E402
from package import (  # noqa: E402
    BINARIES,
    FORBIDDEN_SUFFIXES,
    INVENTORY_VARIANTS,
    NATIVE_PACK_DIR,
    NATIVE_PLATFORMS,
    check_macos_linkage,
    expected_entries,
    is_link,
    is_plugin_name,
    launcher_files,
    launcher_hash_key,
    native_pack_content_problems,
    native_pack_member_ok,
    read_launcher_lock,
    walk_entries,
)

NAME = re.compile(
    r"rerevved-v\d+\.\d+\.\d+-(?:(windows|linux)-x64|(macos)-arm64)\.(zip|tar\.gz)"
)
NATIVE_NAME = re.compile(r"rerevved-v\d+\.\d+\.\d+-windows-x64-native\.zip")
SUFFIX = {"windows": ".zip", "linux": ".tar.gz", "macos": ".tar.gz"}


def archive_entries(path):
    """Return (name, kind, executable) per entry; kind is dir, file or other."""
    entries = []
    if path.name.endswith(".zip"):
        with zipfile.ZipFile(path) as archive:
            for info in archive.infolist():
                mode = info.external_attr >> 16
                if stat.S_IFMT(mode) not in (0, stat.S_IFREG, stat.S_IFDIR):
                    kind = "other"
                elif info.filename.endswith("/"):
                    kind = "dir"
                else:
                    kind = "file"
                entries.append((info.filename, kind, False))
        return entries
    with tarfile.open(path, "r:gz") as archive:
        for member in archive.getmembers():
            if member.isdir():
                kind = "dir"
            elif member.isfile():
                kind = "file"
            else:
                kind = "other"
            entries.append((member.name, kind, bool(member.mode & 0o111)))
    return entries


def directory_entries(path):
    """Return (name, kind, executable) per entry of an extracted directory, never entering links."""
    return [(path.name, "dir", False)] + [
        (f"{path.name}/{name}", kind, executable)
        for name, kind, executable in walk_entries(path)
    ]


def pack_content_problems(path, root, files, is_directory):
    """Hash and parse the native pack members in an archive or extracted directory."""
    base = f"{root}/{NATIVE_PACK_DIR}/"
    if is_directory:
        return native_pack_content_problems(
            files, lambda name: (path / NATIVE_PACK_DIR / name).open("rb")
        )
    with zipfile.ZipFile(path) as archive:
        return native_pack_content_problems(
            files, lambda name: archive.open(base + name)
        )


def check(path, platform, variant="xenos", launcher=None, *, native_pack=False):
    """Return a list of problems with the archive at path.

    The native variant also accepts an extracted directory, which is checked as
    a tar is: it lists every directory. launcher says whether a Windows archive
    must carry the pinned launcher; by default it follows the title's launcher
    lock.
    """
    if native_pack and (platform not in NATIVE_PLATFORMS or variant != "xenos"):
        return ["--with-native-shaders requires the normal Windows archive"]
    if launcher is None:
        lock, lock_problems = read_launcher_lock(package_module.LAUNCHER_LOCK)
        if lock_problems:
            return [f"invalid launcher lock: {problem}" for problem in lock_problems]
        launcher = lock is not None and launcher_hash_key(platform) in lock
    if variant == "native" and platform not in NATIVE_PLATFORMS:
        return [f"the native variant does not support {platform}"]
    problems = []
    if variant == "native" and os.path.lexists(path) and is_link(path):
        return [f"root is a link: {path.name}"]
    is_directory = variant == "native" and path.is_dir()
    if is_directory:
        path = path.resolve()
    match = NAME.fullmatch(path.name)
    if is_directory:
        pass
    elif variant == "native":
        if not NATIVE_NAME.fullmatch(path.name):
            problems.append(f"unexpected archive name: {path.name}")
    elif (
        not match
        or (match.group(1) or match.group(2)) != platform
        or path.name[-len(SUFFIX[platform]) :] != SUFFIX[platform]
    ):
        problems.append(f"unexpected archive name: {path.name}")
    entries = directory_entries(path) if is_directory else archive_entries(path)
    root = path.name.removesuffix(".zip").removesuffix(".tar.gz")
    directories, files = expected_entries(platform, variant, launcher, native_pack)
    seen = {}
    executables = set()
    for name, kind, executable in entries:
        parts = (name[:-1] if name.endswith("/") else name).split("/")
        if (
            name.startswith("/")
            or "\\" in name
            or any(p in ("", ".", "..") for p in parts)
        ):
            problems.append(f"unsafe entry name: {name}")
            continue
        if kind == "other":
            problems.append(f"link or special entry: {name}")
            continue
        normalized = "/".join(parts)
        if normalized in seen:
            problems.append(f"duplicate entry: {normalized}")
        seen[normalized] = kind
        if executable:
            executables.add(normalized)
    roots = {n.split("/", 1)[0] for n in seen}
    if roots and roots != {root}:
        return problems + [
            f"archive must have the single root {root}, found {sorted(roots)}"
        ]
    if seen.get(root, "dir") != "dir":
        problems.append(f"root entry is not a directory: {root}")
    is_tar = is_directory or path.name.endswith(".tar.gz")
    if is_tar and seen.get(root) != "dir":
        problems.append(f"missing root directory entry: {root}")
    seen_files = {
        n[len(root) + 1 :] for n, k in seen.items() if k == "file" and n != root
    }
    seen_directories = {
        n[len(root) + 1 :] for n, k in seen.items() if k == "dir" and n != root
    }
    for relative in sorted(seen_files | seen_directories):
        if pathlib.PurePosixPath(relative).suffix.lower() in FORBIDDEN_SUFFIXES:
            problems.append(f"forbidden suffix: {relative}")
    if variant == "native":
        plugins = {n for n in seen_files if is_plugin_name(n)}
        problems += [f"xenos plugin in native package: {n}" for n in sorted(plugins)]
        seen_files -= plugins
    if variant == "native" or native_pack:
        # Only the pack manifest has a fixed name across shader revisions.
        prefix = f"{NATIVE_PACK_DIR}/"
        pack_files = {n for n in seen_files if n.startswith(prefix) and n not in files}
        valid = {
            n[len(prefix) :]
            for n in seen_files
            if n.startswith(prefix) and native_pack_member_ok(n[len(prefix) :], "file")
        }
        problems += [
            f"unexpected file: {n}"
            for n in sorted(pack_files)
            if n[len(prefix) :] not in valid
        ]
        seen_files -= pack_files
        seen_directories -= {
            n
            for n in seen_directories
            if n.startswith(prefix) and native_pack_member_ok(n[len(prefix) :], "dir")
        }
        if "pack.toml" in valid:
            problems += [
                f"{NATIVE_PACK_DIR}: {p}"
                for p in pack_content_problems(path, root, valid, is_directory)
            ]
    problems += [f"unexpected file: {n}" for n in sorted(seen_files - files)]
    problems += [f"missing file: {n}" for n in sorted(files - seen_files)]
    problems += [
        f"unexpected directory: {n}" for n in sorted(seen_directories - directories)
    ]
    # A tar holds every directory; a zip holds only the empty ones.
    required = directories if is_tar else {"game"}
    problems += [f"missing directory: {n}" for n in sorted(required - seen_directories)]
    executable = BINARIES[platform][0]
    if platform in ("linux", "macos") and f"{root}/{executable}" not in executables:
        problems.append(f"{executable} has no executable mode bit")
    if launcher and platform in ("linux", "macos"):
        launcher_binary = next(
            name for name, _ in launcher_files(platform) if name == "rerevved-launcher"
        )
        if f"{root}/{launcher_binary}" not in executables:
            problems.append(f"{launcher_binary} has no executable mode bit")
    return problems


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=pathlib.Path)
    parser.add_argument("--variant", choices=INVENTORY_VARIANTS, default="xenos")
    parser.add_argument(
        "--platform", choices=("windows", "linux", "macos"), required=True
    )
    parser.add_argument(
        "--macos-root", type=pathlib.Path, help="extracted macOS bundle"
    )
    parser.add_argument(
        "--with-native-shaders",
        action="store_true",
        help="require the native shader pack alongside Xenos on Windows",
    )
    args = parser.parse_args(argv)
    if args.macos_root is not None and args.platform != "macos":
        parser.error("--macos-root requires --platform macos")
    if args.variant == "native" and args.platform not in NATIVE_PLATFORMS:
        parser.error("--variant native supports Windows only")
    problems = check(
        args.archive, args.platform, args.variant, native_pack=args.with_native_shaders
    )
    for problem in problems:
        print(f"error: {problem}", file=sys.stderr)
    if problems:
        return 1
    if args.macos_root is not None:
        check_macos_linkage(args.macos_root)
        print("macOS archive linkage and signatures: PASS")
    name = args.archive.resolve().name if args.archive.is_dir() else args.archive.name
    print(f"inventory: ok {name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
