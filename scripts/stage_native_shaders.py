"""Stage the translated runtime portion of a native shader pack.

The source tree may contain offline microcode, receipts and other assembly
outputs. The player needs only the pack manifest, the manifests it names and
the translated objects those manifests reference. Existing destination files
are retained and are never replaced with different bytes.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import tomllib
from pathlib import Path

import package

DIGEST = re.compile(r"[0-9a-f]{64}")


def _plain_file(path: Path, description: str) -> None:
    if os.path.lexists(path) and package.is_link(path):
        raise ValueError(f"{description} must not be a link: {path}")
    if not path.is_file():
        raise ValueError(f"missing {description}: {path}")


def _plain_directory(path: Path, description: str) -> None:
    if os.path.lexists(path) and package.is_link(path):
        raise ValueError(f"{description} must not be a link: {path}")
    if not path.is_dir():
        raise ValueError(f"missing {description}: {path}")


def _read_toml(path: Path, description: str) -> dict:
    _plain_file(path, description)
    if path.stat().st_size > package.PACK_METADATA_BOUND:
        raise ValueError(f"{description} exceeds the size bound: {path}")
    try:
        return tomllib.loads(path.read_bytes().decode("utf-8"))
    except (UnicodeDecodeError, tomllib.TOMLDecodeError) as error:
        raise ValueError(f"invalid TOML: {path}") from error


def _member_id(value: object, description: str) -> str:
    if not isinstance(value, str) or not package.valid_pack_id(value):
        raise ValueError(f"invalid {description}: {value!r}")
    return value


def _listed_ids(pack: dict, key: str) -> list[str]:
    values = pack.get(key)
    if not isinstance(values, list) or not values:
        raise ValueError(f"pack.toml {key} must be a non-empty array")
    result = [_member_id(value, f"pack.toml {key} entry") for value in values]
    if len(set(result)) != len(result):
        raise ValueError(f"pack.toml {key} contains duplicates")
    return result


def _digest(value: object, description: str) -> str:
    if not isinstance(value, str) or not DIGEST.fullmatch(value):
        raise ValueError(f"invalid {description}: {value!r}")
    return value


def _referenced_objects(stage: dict, stage_path: Path) -> set[tuple[str, str]]:
    variants = stage.get("variants")
    if not isinstance(variants, list) or not variants:
        raise ValueError(f"{stage_path} variants must be a non-empty array")
    objects: set[tuple[str, str]] = set()
    for index, variant in enumerate(variants):
        if not isinstance(variant, dict):
            raise ValueError(f"{stage_path} variant {index} is not a table")
        dxil = variant.get("dxil")
        if dxil is not None:
            objects.add((_digest(dxil, f"{stage_path} variant {index} dxil"), ".dxil"))
        spirv = variant.get("spirv")
        if spirv is not None:
            objects.add((_digest(spirv, f"{stage_path} variant {index} spirv"), ".spv"))
        if dxil is None and spirv is None:
            raise ValueError(f"{stage_path} variant {index} has no translated object")
    return objects


def _files_to_copy(files: list[tuple[Path, Path]]) -> list[tuple[Path, Path]]:
    pending = []
    for source, destination in files:
        if not os.path.lexists(destination):
            pending.append((source, destination))
            continue
        if package.is_link(destination) or not destination.is_file():
            raise ValueError(f"destination is not a plain file: {destination}")
        if (
            source.stat().st_size != destination.stat().st_size
            or source.read_bytes() != destination.read_bytes()
        ):
            raise ValueError(f"refusing to overwrite different file: {destination}")

    return pending


def _validate_cli_path(path: Path, description: str) -> None:
    """Reject path spellings that can escape normal Windows path handling."""
    raw = os.fspath(path).replace("/", "\\")
    if raw.startswith(("\\\\?\\", "\\\\.\\", "\\??\\")):
        raise ValueError(f"{description} must not be a device path: {path}")
    if re.match(r"^[A-Za-z]:[^\\]", raw):
        raise ValueError(f"{description} must not be drive-relative: {path}")
    current = Path(path)
    while True:
        if os.path.lexists(current) and package.is_link(current):
            raise ValueError(f"{description} contains a reparse point: {current}")
        if current.parent == current:
            break
        current = current.parent


def _existing_files(root: Path) -> set[str]:
    result = set()
    if root.exists():
        for name, kind, _ in package.walk_entries(root):
            if kind == "other":
                raise ValueError(f"link or special entry in destination: {name}")
            if kind == "file":
                result.add(name)
    return result


def _validate_contents(root: Path, planned: set[str]) -> None:
    problems = package.native_pack_content_problems(
        planned, lambda name: (root / name).open("rb")
    )
    if problems:
        raise ValueError(f"native shader pack {root}: {problems[0]}")


def stage_native_shaders(
    source: Path, destination: Path, *, allow_existing: bool = False
) -> list[Path]:
    """Stage translated pack files and return the files considered for copying."""
    source = Path(source)
    destination = Path(destination)
    _validate_cli_path(source, "source")
    _validate_cli_path(destination, "destination")
    _plain_directory(source, "source")
    if os.path.lexists(destination):
        _plain_directory(destination, "destination")
    source = source.resolve()
    destination = destination.resolve()
    if (
        source == destination
        or source.is_relative_to(destination)
        or destination.is_relative_to(source)
    ):
        raise ValueError("source and destination must not overlap")

    pack_path = source / package.NATIVE_PACK_MANIFEST
    pack = _read_toml(pack_path, "pack manifest")
    stage_ids = _listed_ids(pack, "stages")
    family_ids = _listed_ids(pack, "families")
    _plain_directory(source / "stages", "stages directory")
    _plain_directory(source / "objects", "objects directory")

    files: list[tuple[Path, Path]] = [
        (pack_path, destination / package.NATIVE_PACK_MANIFEST)
    ]
    translated: set[tuple[str, str]] = set()
    for stage_id in stage_ids:
        relative = Path("stages") / stage_id / "stage.toml"
        if not package.native_pack_member_ok(relative.as_posix(), "file"):
            raise ValueError(f"invalid stage manifest path: {relative}")
        _plain_directory(source / "stages" / stage_id, "stage directory")
        stage_path = source / relative
        stage = _read_toml(stage_path, "stage manifest")
        files.append((stage_path, destination / relative))
        translated.update(_referenced_objects(stage, stage_path))
    for family_id in family_ids:
        relative = Path(family_id) / "family.toml"
        if not package.native_pack_member_ok(relative.as_posix(), "file"):
            raise ValueError(f"invalid family manifest path: {relative}")
        _plain_directory(source / family_id, "family directory")
        family_path = source / relative
        _read_toml(family_path, "family manifest")
        files.append((family_path, destination / relative))

    for digest, extension in sorted(translated):
        relative = Path("objects") / f"{digest}{extension}"
        if not package.native_pack_member_ok(relative.as_posix(), "file"):
            raise ValueError(f"invalid translated object path: {relative}")
        object_path = source / relative
        _plain_file(object_path, "translated shader object")
        files.append((object_path, destination / relative))

    existing = _existing_files(destination)
    planned = {path.relative_to(destination).as_posix() for _, path in files}
    stale = existing - planned
    if stale and not allow_existing:
        raise ValueError(
            "destination contains existing files outside the translated pack: "
            + ", ".join(sorted(stale))
        )

    # Reject unhydrated LFS pointers before writing anything. A retry
    # never replaces a destination file with different bytes.
    _validate_contents(source, planned)
    for source_path, destination_path in _files_to_copy(files):
        destination_path.parent.mkdir(parents=True, exist_ok=True)
        with source_path.open("rb") as src, destination_path.open("xb") as dst:
            shutil.copyfileobj(src, dst)

    if stale:
        _validate_contents(destination, planned)
    else:
        package.check_native_pack(destination)
    return [path for _, path in files]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="dual native shader pack")
    parser.add_argument("destination", type=Path, help="translated player pack")
    parser.add_argument(
        "--allow-existing",
        action="store_true",
        help="retain existing destination files for an local rebuild",
    )
    args = parser.parse_args(argv)
    try:
        stage_native_shaders(
            args.source, args.destination, allow_existing=args.allow_existing
        )
    except (OSError, ValueError) as error:
        parser.error(str(error))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
