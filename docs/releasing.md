# Release process

Windows x64 is the primary player platform. This runbook covers standalone release candidates.
Complete the manual acceptance checklist before landing a release version on
`main`; the workflow does not perform that player acceptance test.

A push to `main`, or a manual `workflow_dispatch` run on `main`, publishes
the CMake project version when no `v<version>` tag exists. The release
workflow builds the Windows, Linux and macOS archives, creates the tag at the
selected commit, and publishes the GitHub release. An already tagged version
publishes nothing. Releases publish as full releases, never as prereleases.

`main` carries releases, `develop` is the integration branch, and native
renderer work uses `native-rendering` with pull requests into `develop`.

## Set the version

1. Update the version in the root `project(rerevved VERSION ...)` declaration
   in [`CMakeLists.txt`](../CMakeLists.txt). Landing that change on `main`
   releases it as `v<version>`.
2. Write the player notes for that version in `docs/release-notes/<version>.md`:
   feature bullets, then a `**Bug Fixes**` line and its bullets. Use `-`
   bullets and backticks for file and setting names. The launcher's
   **What's New** shows these lines, and the release page shows them under
   **Version <version> Notes** after GitHub's generated change list. The
   release workflow stops before tagging when the file is missing or empty.
3. After building and packaging, confirm that the archive name uses the project
   version. The window title and Windows executable tooltip intentionally omit it.

## Build the release candidate

1. Follow [Development](development.md#build-without-launching) to build a
   Release candidate from a fresh `out/build/win-amd64-release/` directory and
   run its checks and tests.

2. Assemble the bundled mods and map packs from a `rerevved-mods` checkout at
   the commit in [`rerevved-mods.lock.json`](../rerevved-mods.lock.json), then
   [stage the translated pack](#checking-a-native-windows-layout) and
   create the release archive:

   ```powershell
   python .\scripts\assemble_mods.py --mods-checkout ..\rerevved-mods
   python .\scripts\package.py --mods-dir out\bundled-mods --maps-dir out\bundled-maps --native-shader-pack <staged-pack>
   ```

   When [Pin the launcher](#pin-the-launcher) applies, that is, when the
   Windows hash is present in `rerevved-launcher.lock.json`, `package.py` also
   requires `--launcher-exe` and `--launcher-licenses`. Download
   `rerevved-launcher.exe` and `rerevved-launcher-licenses.txt` from the
   launcher release named by the lock (`.../releases/download/v<version>/` in
   its repository) and add them to the command:

   ```powershell
   python .\scripts\package.py --mods-dir out\bundled-mods --maps-dir out\bundled-maps --native-shader-pack <staged-pack> --launcher-exe <download>\rerevved-launcher.exe --launcher-licenses <download>\rerevved-launcher-licenses.txt
   ```

   Without a lock, omit both options. They are refused.

   Assembly rejects a checkout at another commit or with local changes, and a
   mods title lock that is not an ancestor of the release commit. The assembly
   output directories must not exist; choose new `--out` and
   `--maps-out` paths and pass the same paths to `package.py --mods-dir` and
   `--maps-dir` when preserving prior output.

3. Inspect `out/rerevved-v<version>-windows-x64.zip`. Confirm that it contains
   the executable, runtime libraries, the selected license files, player
   README, the bundled default logo asset pack, the bundled mods under
   `mods/`, map packs under `maps/`, and an empty `game/`
   directory, with no retail content, user files, or `mod_order.txt`. The
   Windows archive also contains the online server CLI `rexglue.exe`, `host-online.cmd`,
   `host-online.ps1`, `host-manual.cmd` and `ONLINE.txt` for online
   play. When the Windows hash is present in `rerevved-launcher.lock.json`, it
   also contains `rerevved-launcher.exe` at the archive root and
   `licenses/rerevved-launcher-licenses.txt`.

Linux packaging produces a `.tar.gz` archive from a Linux Release binary. The
release workflow publishes it beside the Windows `.zip`. Record the build
environment. When the lock has the optional `linux_sha256` field, the
workflow also downloads `rerevved-launcher-linux-x64` and the shared
`rerevved-launcher-licenses.txt`; packaging stages the binary as executable
`rerevved-launcher` beside `rerevved`.

macOS packaging produces `rerevved-v<version>-macos-arm64.tar.gz`, an archive
for Apple Silicon with a Vulkan-capable GPU and macOS 13.3 or newer.
It uses Xenos over Vulkan/MoltenVK and preserves executable permissions.
CI includes the runtime libraries, Xenos plugin, Vulkan loader, MoltenVK and
dependency licenses. The ICD JSON uses a relative library path. Packaging
rewrites library paths before ad hoc signing. CI checks architecture, minimum
OS, library paths and signatures after extraction. The archive is not notarized.
When the lock has the optional `macos_sha256` field, the workflow also
downloads `rerevved-launcher-macos-arm64` and the shared
`rerevved-launcher-licenses.txt`; packaging stages the binary as executable
`rerevved-launcher` beside `rerevved`. The network scripts, server probe and
native shader option remain Windows-only.

For local packaging, supply `--platform macos --arch arm64 --macos-licenses <dir>`,
`--mods-dir <assembled-mods>` and `--maps-dir <assembled-maps>`. The license
directory holds the pinned dependency notices assembled by the macOS job in
[`build.yml`](../.github/workflows/build.yml). Validate the archive with
`scripts/check_package_inventory.py --platform macos <archive> --macos-root <extracted-bundle>`.

On first launch, right-click `rerevved` and choose Open. If blocked, remove
quarantine from the trusted extracted folder with
`xattr -dr com.apple.quarantine <extracted-bundle>`, then open it.

The Windows online server CLI comes from the build directory or the SDK install
recorded by `rexglue_DIR` in its `CMakeCache.txt`. Use
`--sdk-bin <matching-sdk>/bin` to override that lookup with the SDK used to
build the title. It needs the packaged `rexruntime.dll` beside it.

The package includes `LICENSE.txt` and `licenses/REXGLUE-LICENSE.txt`.

Packaging also writes three JSON files, all ASCII:

- `rerevved-release.json` sits at the archive root, inside the top-level
  folder. It lists the version, the platform and, for every other regular
  file, its path, size and SHA-256 hash.
- `recomplauncher.json` sits beside it and is the third-party RecompLauncher
  profile: the project name, its GitHub repository and the program to start.
  It is listed in `rerevved-release.json`.
- `out/rerevved-release-<platform>-<arch>.json` is not in the archive. It repeats
  the contents of `rerevved-release.json` and adds the archive name, size and
  hash, the top-level folder name, the release notes URL and, when
  `docs/release-notes/<version>.md` exists, its text as `notes`. CI uploads it
  with the archive, and the release workflow publishes it beside the archives.

### Checking a native Windows layout

Windows releases include `rexgpu-xenos.dll` and a translated pack for the
[experimental option](configuration.md#experimental-native-rendering).
Use a launcher release that supports the option. CI requires the pack for
releases. Ordinary CI builds can produce a Xenos-only archive when the
pack is absent.

Run `python scripts/stage_native_shaders.py <pack> <staged-pack>` with a
fresh destination outside the packaging output directory. The script copies
the manifests and the translated objects they reference. The offline
`.ucode.be.bin` files and assembly receipts stay out of the archive.
Supply the staged path explicitly to `package.py`. The pack beside the
build executable is never included automatically. For a staged pack under
`out/build`, pass `--out-dir out/candidate` to keep the two paths separate.

Run `python scripts/check_package_inventory.py --platform windows
--with-native-shaders <archive>` to require both Xenos and the shader pack.
Without this flag the standard inventory check rejects a pack. Test the
default launch, the experimental option and log export on Windows.

### Checking a native-only layout

`check_package_inventory.py --platform windows --variant native
<archive-or-extracted-directory>` validates an existing Windows x64 native
layout, either `rerevved-v<version>-windows-x64-native.zip` or an extracted
directory. Only the native variant accepts a directory. The default variant is
`xenos`. The native inventory is the Xenos inventory without `rexgpu-xenos.dll`,
plus `native-shaders/`, the shader pack the native renderer loads from beside
the executable. It excludes links, junctions and the Xenos plugin, whatever its
case, trailing dots or spaces, or directory. The check covers the pack
contract only:

- Layout: `pack.toml`, `stages/<id>/stage.toml`,
  `objects/<sha256>.{dxil,spv}` and `<name>/family.toml`. Ids and
  names follow the loader's id rule (lowercase letters, digits, `.`, `_`, `-`;
  at most 64 characters; no `..`) and also exclude a trailing dot and the
  Windows device names, which Windows cannot extract faithfully.
  `objects/family.toml` and `stages/family.toml` are family paths.
- Every file is non-empty and within the loader's size limit (1 MiB metadata,
  4 MiB objects). Objects must match their SHA-256 file names and the DXBC
  or SPIR-V signature for their extension. All manifests must parse as
  UTF-8 TOML, including the required `pack.toml`.

The game validates pack identity, shader manifests and references at startup,
so a layout that passes the script can still be refused there.

## Pin the launcher

The optional launcher is built and released from its own repository. The title
ships each platform launcher only when its optional platform hash is present in
`rerevved-launcher.lock.json`:

```json
{
  "repository": "https://github.com/ReRevvedRecomp/rerevved-launcher",
  "version": "<MAJOR.MINOR.PATCH, optionally -prerelease>",
  "sha256": "<64 lowercase hex digits of rerevved-launcher.exe>",
  "licenses_sha256": "<64 lowercase hex digits of rerevved-launcher-licenses.txt>",
  "linux_sha256": "<optional hash of rerevved-launcher-linux-x64>",
  "macos_sha256": "<optional hash of rerevved-launcher-macos-arm64>"
}
```

The version is SemVer 2.0 `MAJOR.MINOR.PATCH` with an optional pre-release, such
as `1.2.3` or `1.2.3-rc.1`, and no leading `v`. Build metadata (`+...`) is
rejected on purpose, because the version becomes a release tag and download URL.

Release in this order:

1. Release the launcher. Its release workflow publishes the available raw
   assets (`rerevved-launcher.exe`, `rerevved-launcher-linux-x64`, and
   `rerevved-launcher-macos-arm64`) plus `rerevved-launcher-licenses.txt` at
   the tag `v<version>`.
2. Update `rerevved-launcher.lock.json` to that version and the SHA-256 values
   of the Windows asset, shared licenses, and any Unix assets to ship, then
   land it. Existing locks with only the Windows fields remain valid.
3. Release the title.

`scripts/check_pins.py` validates the lock when it exists. The Windows CI job
downloads the Windows assets from `v<version>` and passes them to
`scripts/package.py` as `--launcher-exe` and `--launcher-licenses`. The Linux
and macOS jobs use `--launcher-binary` with their platform raw asset. Packaging
fails unless each supplied file's SHA-256 equals the corresponding lock field,
then stages Windows as `rerevved-launcher.exe` and Unix as executable
`rerevved-launcher`, with `licenses/rerevved-launcher-licenses.txt`; the
release manifest and inventory list those files like any other. A missing
platform hash leaves that platform package without a launcher. Without a
lock, packaging ships no launcher and both options are refused.

For a local Windows package with a lock, pass the matching launcher files:

```powershell
python .\scripts\package.py --mods-dir out\bundled-mods --maps-dir out\bundled-maps --native-shader-pack <staged-pack> --launcher-exe <path>\rerevved-launcher.exe --launcher-licenses <path>\rerevved-launcher-licenses.txt
```

For a pinned Linux or macOS package, pass the matching raw asset with
`--launcher-binary` and the same shared license file. The staged output name is
`rerevved-launcher`, regardless of the downloaded asset name.

The Windows launcher's **Check Network** runs `rexglue.exe online-probe`, so
the SDK lock must name an SDK commit that provides that command before a title
that ships the Windows launcher is released. The network scripts, server probe
and native shader option remain Windows-only.

## Accept the standalone archive

Use a new extraction directory and isolated test user data. These are manual
acceptance checks, not claims made by archive assembly or CI. Complete every
item for Windows before publication. For Linux and macOS builds, record
untested items and ask testers to report results:

- [ ] First run accepts a legally owned ISO and starts with the extracted
  content.
- [ ] First run accepts an extracted content folder and remembers it.
- [ ] Controller navigation reaches and operates the front end.
- [ ] Keyboard navigation reaches and operates the front end.
- [ ] A game can be saved, exited, launched again, and reloaded.
- [ ] One complete match reaches its natural end state.
- [ ] F2 lists every bundled mod, disabled, with no compatibility or
  activation diagnostic.
- [ ] The release renders with Xenos, and Display exposes the player
  presentation settings.
- [ ] The archive and staged tree contain no retail content, saves, logs,
  caches, or paths specific to one machine.

Record the version, archive checksum, build environment, and acceptance result
in the release notes. State which Linux and macOS arm64 player checks remain
untested.
