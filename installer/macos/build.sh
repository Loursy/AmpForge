#!/usr/bin/env bash
# Builds AmpForge's macOS plugins natively (no cross-compile needed, unlike
# installer/windows/build.sh - DPF targets macOS directly from a macOS
# host/runner via its own CoreAudio/CoreMIDI/Cocoa backends). Mirrors
# installer/linux/docker-entrypoint.sh's plain CMake + Ninja build; this is
# what CI (.github/workflows/macos-build.yml) uses too, so a local run here
# reproduces exactly what a release build does.
#
# Output lands in build-macos/bin, ready for installer/macos/package.sh.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="$REPO_ROOT/${BUILD_DIR:-build-macos}"

# Compile the release version into the app so its update checker compares
# against the correct current version. Release CI passes this through from
# the git tag; a local run leaves it empty and the root CMakeLists' own
# AMPFORGE_VERSION default applies. Kept as a plain string (rather than a
# bash array) so this stays valid in macOS's stock bash 3.2 under `set -u`.
VERSION_ARG=""
if [[ -n "${AMPFORGE_VERSION:-}" ]]; then
    VERSION_ARG="-DAMPFORGE_VERSION=${AMPFORGE_VERSION}"
fi

# shellcheck disable=SC2086 # intentional: empty means "no argument"
cmake -S "$REPO_ROOT" -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo ${VERSION_ARG}
cmake --build "$BUILD_DIR"
