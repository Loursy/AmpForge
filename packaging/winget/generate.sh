#!/usr/bin/env bash
# Generates the three winget manifests for a released AmpForge installer.
#
# Usage:
#   packaging/winget/generate.sh <version> <sha256> [installer-url]
#
# Example:
#   packaging/winget/generate.sh 0.6.0 0123...abcd
#
# The checksum comes from the release's AmpForge-<version>-Setup.exe.sha256
# (installer/windows/build.sh publishes it). Nothing is submitted here; see
# packaging/README.md for the wingetcreate commands.
set -euo pipefail

if [[ $# -lt 2 || $# -gt 3 ]]; then
    echo "usage: $0 <version> <sha256> [installer-url]" >&2
    exit 2
fi

VERSION="$1"
# Uppercase with tr rather than ${2^^}: macOS's stock bash is 3.2, and this
# script is also meant to run on a maintainer's Mac.
SHA256="$(printf '%s' "$2" | tr '[:lower:]' '[:upper:]')"
URL="${3:-https://github.com/Loursy/AmpForge/releases/download/v${VERSION}/AmpForge-${VERSION}-Setup.exe}"

if [[ ! "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    echo "error: version must look like 0.6.0 (got '$VERSION')" >&2
    exit 2
fi
if [[ ! "$SHA256" =~ ^[0-9A-F]{64}$ ]]; then
    echo "error: sha256 must be 64 hex characters (got '$SHA256')" >&2
    exit 2
fi

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT_DIR="$REPO_ROOT/packaging/winget/manifests/l/Loursy/AmpForge/$VERSION"
mkdir -p "$OUT_DIR"

cat > "$OUT_DIR/Loursy.AmpForge.yaml" <<EOF
# yaml-language-server: \$schema=https://aka.ms/winget-manifest.version.1.6.0.schema.json
PackageIdentifier: Loursy.AmpForge
PackageVersion: $VERSION
DefaultLocale: en-US
ManifestType: version
ManifestVersion: 1.6.0
EOF

cat > "$OUT_DIR/Loursy.AmpForge.installer.yaml" <<EOF
# yaml-language-server: \$schema=https://aka.ms/winget-manifest.installer.1.6.0.schema.json
PackageIdentifier: Loursy.AmpForge
PackageVersion: $VERSION
MinimumOSVersion: 10.0.0.0
# installer/windows/ampforge.nsi is an NSIS script; winget runs it with /S.
InstallerType: nullsoft
Scope: machine
InstallModes:
  - interactive
  - silent
  - silentWithProgress
UpgradeBehavior: install
AppsAndFeaturesEntries:
  - DisplayName: AmpForge
    DisplayVersion: $VERSION
    Publisher: Loursy
Installers:
  - Architecture: x64
    InstallerLocale: en-US
    InstallerUrl: $URL
    InstallerSha256: $SHA256
ManifestType: installer
ManifestVersion: 1.6.0
EOF

cat > "$OUT_DIR/Loursy.AmpForge.locale.en-US.yaml" <<EOF
# yaml-language-server: \$schema=https://aka.ms/winget-manifest.defaultLocale.1.6.0.schema.json
PackageIdentifier: Loursy.AmpForge
PackageVersion: $VERSION
PackageLocale: en-US
Publisher: Loursy
PublisherUrl: https://github.com/Loursy
PackageName: AmpForge
PackageUrl: https://github.com/Loursy/AmpForge
License: GPL-3.0-or-later
LicenseUrl: https://github.com/Loursy/AmpForge/blob/main/LICENSE
ShortDescription: Guitar amp simulator plugin and standalone app (VST3, CLAP, LV2).
Description: A single plugin that hosts a full, reorderable pedalboard-and-amp chain internally, with 19 effects, NAM model loading, IR cabinets, a tuner, and built-in presets. Installs VST3, CLAP and LV2 plugins plus the standalone Windows app.
Moniker: ampforge
Tags:
  - audio
  - guitar
  - amp
  - vst3
  - clap
  - lv2
  - plugin
ManifestType: defaultLocale
ManifestVersion: 1.6.0
EOF

echo "Wrote:"
printf '  %s\n' "$OUT_DIR"/*.yaml
echo
echo "Validate and submit from Windows (see packaging/README.md):"
echo "  winget validate --manifest \"$OUT_DIR\""
echo "  wingetcreate submit --token <github-token> \"$OUT_DIR\""
