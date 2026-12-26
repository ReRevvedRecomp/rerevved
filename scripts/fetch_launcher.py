"""Fetch the optional launcher assets selected by the title lock."""

import argparse
import pathlib
import shutil
import sys
import urllib.request

from check_pins import LAUNCHER_PLATFORM_HASHES, read_launcher_lock

REPO = pathlib.Path(__file__).resolve().parent.parent
LICENSE_ASSET = "rerevved-launcher-licenses.txt"
PLATFORM_ASSETS = {
    "windows": ("rerevved-launcher.exe", "sha256"),
    "linux": ("rerevved-launcher-linux-x64", LAUNCHER_PLATFORM_HASHES["linux"]),
    "macos": (
        "rerevved-launcher-macos-arm64",
        LAUNCHER_PLATFORM_HASHES["macos"],
    ),
}


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--platform", choices=tuple(PLATFORM_ASSETS), required=True)
    parser.add_argument(
        "--output-dir", type=pathlib.Path, required=True, help="download directory"
    )
    parser.add_argument(
        "--lock", type=pathlib.Path, default=REPO / "rerevved-launcher.lock.json"
    )
    parser.add_argument(
        "--github-output",
        type=pathlib.Path,
        help="GITHUB_OUTPUT file to receive present, version, binary and licenses",
    )
    return parser.parse_args(argv)


def write_output(path, values):
    if path is None:
        return
    with path.open("a", encoding="ascii", newline="\n") as output:
        for key, value in values.items():
            output.write(f"{key}={value}\n")


def download(url, destination):
    with urllib.request.urlopen(url) as response, destination.open("wb") as output:
        shutil.copyfileobj(response, output)


def main(argv=None):
    args = parse_args(argv)
    lock, problems = read_launcher_lock(args.lock)
    if problems:
        for problem in problems:
            print(f"error: {problem}", file=sys.stderr)
        return 1
    asset, hash_key = PLATFORM_ASSETS[args.platform]
    if lock is None or hash_key not in lock:
        print(f"launcher: no {hash_key}; packaging without {asset}")
        write_output(args.github_output, {"present": "false"})
        return 0

    args.output_dir.mkdir(parents=True, exist_ok=True)
    base = f"{lock['repository']}/releases/download/v{lock['version']}"
    binary = args.output_dir / asset
    licenses = args.output_dir / LICENSE_ASSET
    try:
        download(f"{base}/{asset}", binary)
        download(f"{base}/{LICENSE_ASSET}", licenses)
    except OSError as error:
        print(f"error: launcher download failed: {error}", file=sys.stderr)
        return 1
    write_output(
        args.github_output,
        {
            "present": "true",
            "version": lock["version"],
            "binary": binary,
            "licenses": licenses,
        },
    )
    print(f"launcher: fetched {asset} and {LICENSE_ASSET}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
