"""Optional launcher asset fetch tests."""

import contextlib
import hashlib
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "scripts"))
import fetch_launcher  # noqa: E402


class FetchLauncherTests(unittest.TestCase):
    def lock(self, **extra):
        return {
            "repository": "https://github.com/ReRevvedRecomp/rerevved-launcher",
            "version": "1.2.3",
            "sha256": "ab" * 32,
            "licenses_sha256": "cd" * 32,
            **extra,
        }

    def write_lock(self, root, lock):
        path = root / "rerevved-launcher.lock.json"
        path.write_text(json.dumps(lock), encoding="ascii")
        return path

    def run_fetch(self, root, platform, lock, *, download=None):
        lock_path = self.write_lock(root, lock)
        output = root / "output"
        github_output = root / "github-output"
        argv = [
            "--platform",
            platform,
            "--lock",
            str(lock_path),
            "--output-dir",
            str(output),
            "--github-output",
            str(github_output),
        ]
        patch = (
            mock.patch.object(fetch_launcher, "download", download)
            if download is not None
            else contextlib.nullcontext()
        )
        with patch:
            code = fetch_launcher.main(argv)
        values = {}
        if github_output.is_file():
            for line in github_output.read_text(encoding="ascii").splitlines():
                key, value = line.split("=", 1)
                values[key] = value
        return code, output, values

    def test_missing_platform_hash_skips_download(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            with mock.patch.object(fetch_launcher, "download") as download:
                code, output, values = self.run_fetch(root, "linux", self.lock())
            self.assertEqual(code, 0)
            download.assert_not_called()
            self.assertFalse(output.exists())
            self.assertEqual(values, {"present": "false"})

    def test_platform_asset_and_shared_license_are_downloaded(self):
        payloads = {
            "rerevved-launcher-linux-x64": b"linux launcher",
            "rerevved-launcher-licenses.txt": b"shared license",
        }

        def fake_download(url, destination):
            destination.write_bytes(payloads[destination.name])

        lock = self.lock(
            linux_sha256=hashlib.sha256(
                payloads["rerevved-launcher-linux-x64"]
            ).hexdigest()
        )
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            code, output, values = self.run_fetch(
                root, "linux", lock, download=fake_download
            )
            self.assertEqual(code, 0)
            self.assertEqual(
                (output / "rerevved-launcher-linux-x64").read_bytes(),
                payloads["rerevved-launcher-linux-x64"],
            )
            self.assertEqual(
                (output / "rerevved-launcher-licenses.txt").read_bytes(),
                payloads["rerevved-launcher-licenses.txt"],
            )
            self.assertEqual(values["present"], "true")
            self.assertEqual(values["version"], "1.2.3")
            self.assertEqual(
                Path(values["binary"]), output / "rerevved-launcher-linux-x64"
            )
            self.assertEqual(
                Path(values["licenses"]), output / "rerevved-launcher-licenses.txt"
            )

    def test_bad_lock_fails_before_download(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            lock = self.lock(linux_sha256="not-a-hash")
            with mock.patch.object(fetch_launcher, "download") as download:
                code, _, values = self.run_fetch(root, "linux", lock)
            self.assertEqual(code, 1)
            download.assert_not_called()
            self.assertEqual(values, {})


if __name__ == "__main__":
    unittest.main()
