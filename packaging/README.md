# Packaging channels

AmpForge is distributed primarily through [GitHub
Releases](https://github.com/Loursy/AmpForge/releases). This directory holds
the manifests for the package managers we want to be in, so publishing a
release doesn't require rewriting them from scratch.

Nothing here is published automatically. These are the files to copy into
the relevant repository once the release exists and its checksums are
known; see each section for what to run.

## What goes where

| Channel | Platform | Artifact used | Status |
| --- | --- | --- | --- |
| GitHub Releases | all | everything | published by CI on every `v*` tag |
| AUR (`ampforge-bin`) | Arch Linux | `AmpForge-<version>-linux-x86_64.tar.gz` | manifest ready |
| Homebrew cask (custom tap) | macOS | `AmpForge-<version>-macos.zip` | manifest ready |
| winget | Windows | `AmpForge-<version>-Setup.exe` | manifest generator ready |

Flatpak is deliberately not attempted: AmpForge is a plugin first, and
sandboxing a plugin that must be discovered by a host's own plugin scanner
adds far more packaging complexity than it removes. Snap is out for the
same reason.

## The checksum rule

Every release ships `<asset>.sha256` next to the asset. Package manifests
must use that digest, not a locally re-computed one from a rebuilt file -
that's what makes "the tarball the user gets" and "the tarball the
manifest describes" provably the same bytes. If a manifest is prepared
before the tag is pushed, its hash is a placeholder; update it after.

All three formats pin an exact version. None of them track `latest`, so a
new release is a deliberate manifest update, not a silent surprise.

## Arch (AUR)

`aur/ampforge-bin/PKGBUILD` installs the prebuilt release tarball:

- standalone as `/usr/bin/ampforge`
- VST3 in `/usr/lib/vst3/ampforge_main.vst3`
- CLAP in `/usr/lib/clap/ampforge_main.clap`
- LV2 in `/usr/lib/lv2/ampforge_main.lv2`

It is `-bin` on purpose: AUR's `build()` is not allowed network access, and
a from-source build would make CMake's `FetchContent` download DPF and
NeuralAmpModelerCore mid-build. The release tarball is built in the
project's pinned glibc 2.35 Docker image, so it runs on any Arch system.

Before pushing to the AUR:

```bash
cd packaging/aur/ampforge-bin
# pkgver, sha256sums: replace SKIP with the released tarball's digest
updpkgsums
makepkg --printsrcinfo > .SRCINFO
makepkg -si          # local smoke test
```

Then push `PKGBUILD` and `.SRCINFO` to
`ssh://aur@aur.archlinux.org/ampforge-bin.git`.

## macOS (Homebrew cask)

`homebrew/Casks/ampforge.rb` is a cask for a custom tap (for example
`Loursy/homebrew-ampforge`), not homebrew-cask: homebrew-cask expects
notarized software, and this build is signed with nothing. The cask
installs:

- `ampforge` into Homebrew's `bin`
- the three plugin bundles into `~/Library/Audio/Plug-Ins/{VST3,CLAP,LV2}`

Like the README's manual install, first launch may need the quarantine
attribute cleared. Because the cask downloads with curl rather than a
browser, macOS usually won't attach quarantine in the first place; if it
does, the caveat printed after install says what to run.

To publish:

```bash
# in the tap repository
mkdir -p Casks
cp packaging/homebrew/Casks/ampforge.rb Casks/
# replace the sha256 placeholder with the released zip's digest
brew audit --cask --strict Casks/ampforge.rb
brew install --cask ./Casks/ampforge.rb
```

## Windows (winget)

`winget/generate.sh` writes the three manifest files winget needs
(version, installer, default locale) from the release version, the
installer's SHA-256, and its download URL:

```bash
packaging/winget/generate.sh 0.6.0 <sha256> \
  > /tmp/ampforge-winget.txt
```

The script prints the paths it wrote under `winget/manifests/`. Validate
and submit from Windows with [wingetcreate](https://github.com/microsoft/winget-create):

```powershell
winget validate --manifest .\packaging\winget\manifests\l\Loursy\AmpForge\0.6.0
wingetcreate submit --token <github-token> .\packaging\winget\manifests\l\Loursy\AmpForge\0.6.0
```

The manifest declares `InstallerType: nullsoft` (the NSIS installer
supports `/S`) and `Scope: machine`, matching `RequestExecutionLevel
admin` in `installer/windows/ampforge.nsi`. It installs the plugins and
the optional standalone app in one pass.

## What package managers do not cover

- **Plugin auto-update.** Plugins never check the network. A package
  manager upgrade is the update path there.
- **The Linux one-click standalone updater.** A package-manager install
  is expected to be upgraded by the package manager; the in-app updater
  writes to the user's install directory and is meant for the tarball /
  `install.sh` layout.
- **Projects and presets.** They live under the user's home directory and
  are never owned by a package. Uninstalling a package must not delete
  them - see [docs/COMPATIBILITY.md](../docs/COMPATIBILITY.md).
