#!/usr/bin/env bash
# Runs inside the image built from installer/linux/Dockerfile, with the repo
# bind-mounted at /workspace (see docker-build.sh). Just a normal CMake +
# Ninja build - BUILD_DIR defaults to build-docker rather than build/ so it
# can't collide with (or get confused with) a native build already sitting
# in build/ from the host's own toolchain.
set -euo pipefail

BUILD_DIR="${BUILD_DIR:-build-docker}"

# Compile the release version into the app so its update checker compares
# against the correct current version. Release CI passes this through from
# the git tag; a local run leaves it empty and the root CMakeLists' own
# AMPFORGE_VERSION default applies. Kept as a plain string (rather than a
# bash array) so this stays valid in bash 3.2 under `set -u` too - an empty
# unquoted expansion simply contributes no argument below.
VERSION_ARG=""
if [[ -n "${AMPFORGE_VERSION:-}" ]]; then
    VERSION_ARG="-DAMPFORGE_VERSION=${AMPFORGE_VERSION}"
fi

# shellcheck disable=SC2086 # intentional: empty means "no argument"
cmake -S . -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo ${VERSION_ARG}
cmake --build "$BUILD_DIR"
