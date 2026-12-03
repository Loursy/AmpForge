#!/usr/bin/env bash
# Cross-compiles AmpForge's Windows plugins (VST3/CLAP/LV2) and the
# standalone app with mingw-w64 from Linux (see
# cmake/toolchain-mingw64.cmake) and packages them into the NSIS installer
# (installer/windows/ampforge.nsi) - the same steps a developer would
# otherwise run by hand. CI (.github/workflows/windows-build.yml) runs this
# exact script, so a release built there is reproducible on a dev machine
# too - mirrors installer/linux/docker-build.sh's role for the Linux build.
#
# The standalone app needs no SDL2 here: DPF's jack target uses the
# vendored RtAudio WASAPI backend on Windows (cmake/DPF-plugin.cmake sets
# HAVE_RTAUDIO for WIN32 unconditionally) and statically links the MinGW
# runtime, so the .exe is self-contained apart from the Windows UCRT.
#
# Requires a mingw-w64 cross-compiler (x86_64-w64-mingw32-gcc/g++), CMake
# 3.24+ (plugins/04-chain/CMakeLists.txt's WHOLE_ARCHIVE workaround needs
# it), Ninja, NSIS's makensis, and Wine (DPF's LV2 build actually runs a
# small cross-compiled .exe mid-build to generate .ttl metadata - see
# cmake/toolchain-mingw64.cmake's CMAKE_CROSSCOMPILING_EMULATOR comment) -
# e.g. on Debian/Ubuntu:
#   sudo apt install mingw-w64 nsis cmake ninja-build wine
#
# VERSION defaults to installer/windows/ampforge.nsi's own hardcoded
# PRODUCT_VERSION (keep that in sync with installer/linux/package.sh's own
# VERSION default and the git tag by hand - there's no CMake project
# version yet), but can be overridden the same way package.sh's VERSION
# can:
#   VERSION=0.3.0 installer/windows/build.sh
# CI does exactly this on a tag push, deriving VERSION from the git tag
# itself, so a released installer's version always matches its tag with
# no hand-editing of ampforge.nsi required.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="$REPO_ROOT/build-windows"

# Compile the release version into the app so its update checker compares
# against the correct current version. Release CI passes this through from
# the git tag; a local run leaves it empty and the root CMakeLists' own
# AMPFORGE_VERSION default applies.
VERSION_ARG=""
if [[ -n "${AMPFORGE_VERSION:-}" ]]; then
    VERSION_ARG="-DAMPFORGE_VERSION=${AMPFORGE_VERSION}"
fi

# shellcheck disable=SC2086 # intentional: empty means "no argument"
cmake -S "$REPO_ROOT" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$REPO_ROOT/cmake/toolchain-mingw64.cmake" \
    -DCMAKE_BUILD_TYPE=Release ${VERSION_ARG}
cmake --build "$BUILD_DIR"

NSIS_ARGS=()
if [[ -n "${VERSION:-}" ]]; then
    NSIS_ARGS+=("-DPRODUCT_VERSION=${VERSION}")
fi
makensis "${NSIS_ARGS[@]}" "$REPO_ROOT/installer/windows/ampforge.nsi"

# Publish a checksum next to the installer too, matching the Linux/macOS
# assets - the Windows standalone only notifies and opens the release page
# (no one-click install), but the digest gives winget/package-manager and
# manual installers a verifiable copy for free.
for exe in "$BUILD_DIR"/AmpForge-*-Setup.exe; do
    [[ -e "$exe" ]] || continue
    ( cd "$BUILD_DIR" && sha256sum "$(basename "$exe")" > "$(basename "$exe").sha256" )
done

echo "Wrote ${BUILD_DIR#"$REPO_ROOT/"}/AmpForge-${VERSION:-<see ampforge.nsi>}-Setup.exe"
