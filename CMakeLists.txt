# 3.17, not something lower - GIT_SUBMODULES_RECURSE below (on the DPF
# FetchContent_Declare) was only added in CMake 3.17. Understating this let
# an older CMake (e.g. 3.16.3, still what Ubuntu 20.04's apt ships) silently
# mis-parse that unrecognized keyword instead of refusing to configure -
# the actual symptom was a confusing "could not create work tree dir ''"
# from the FetchContent git clone step, not a clear version error.
cmake_minimum_required(VERSION 3.17)
# Single source of truth for the version the running app reports to its
# update checker. Release CI overrides this with the git tag (see the
# installer scripts / .github workflows), while a local build keeps this
# default - keep it in sync with installer/{linux,macos}/package.sh and
# installer/windows/ampforge.nsi when bumping by hand.
set(AMPFORGE_VERSION "0.7.1" CACHE STRING "AmpForge release version")
project(AmpForge VERSION ${AMPFORGE_VERSION})

# The RC language is what compiles a Windows resource script (.rc) - here just
# the standalone app's icon, see plugins/04-chain/resources/ampforge.rc. CMake
# normally turns it on by itself for a Windows target; enabling it explicitly
# keeps the icon from silently vanishing on a generator/config where it did
# not, and is a no-op where it already is on.
if(WIN32)
  enable_language(RC)
endif()

# TONE3000 publishable key (their OAuth client_id), baked into the chain
# plugin's UI so the NAM/Cabinet cards can open TONE3000's tone picker.
#
# This is a public application identifier, not a secret: TONE3000 shows it on
# every authorize page, so shipping it in a binary is expected. The value
# below is the community key TONE3000 publishes in their MIT-licensed
# reference plugin for source builds and distro packages. Official AmpForge
# releases should pass their own with
# -DAMPFORGE_TONE3000_CLIENT_ID=t3k_pub_... (override it in CI or the
# installer scripts), and passing an empty string turns the integration off
# entirely. The *secret* key (t3k_cs_...) must never be used here: it is a
# server credential and must never reach a user's machine.
set(AMPFORGE_TONE3000_CLIENT_ID "t3k_pub_Ej7NYu-huVjA5TwLPTb_7xTblnD4ghQG"
    CACHE STRING "TONE3000 publishable key (OAuth client_id); empty disables the integration")

# core/*.hpp (shared by every plugin, including the 01-gain/02-amp/03-screamer
# scaffolding ones that don't link nam_core and so don't otherwise get a C++
# standard bumped onto them - see nam_core's own cxx_std_20 requirement
# below) uses std::clamp throughout, a C++17 addition to <algorithm> - with
# no minimum standard set anywhere, every target was silently compiling
# against whatever the host compiler's own unstated default happens to be.
# That held up only by accident: GCC defaulted to C++17 from GCC 11 onward,
# so it went unnoticed on any GCC 11+ toolchain (including this repo's own
# Docker build image and every dev machine tested on so far) - GCC 10 (still
# Debian 11's default `gcc`, and prior to that, plain std::clamp isn't even
# declared) fails outright with "'clamp' is not a member of 'std'" despite
# <algorithm> being included, since the feature itself is version-gated
# inside libstdc++'s own header, not just missing an include. Setting this
# explicitly removes the dependency on the compiler's default entirely.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Default to an optimized build when the generator wasn't told otherwise -
# an unset CMAKE_BUILD_TYPE compiles with no -O flags at all, which is
# nowhere near real-time-safe for the DSP in these plugins (e.g. the
# tuner's autocorrelation alone was measured to exceed a full audio-thread
# core's real-time budget unoptimized, vs ~15% of one optimized). Only
# applies to single-config generators (Makefiles/Ninja); multi-config
# generators (Xcode/Visual Studio) pick the config at build time instead.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE "RelWithDebInfo" CACHE STRING "Build type" FORCE)
endif()

# --- Fetch DPF automatically instead of using a git submodule ---
# This means anyone can just `git clone` this repo normally (no
# --recursive needed) and run `cmake ..` - CMake will download DPF
# itself on first configure. Pinned to a specific commit so builds
# stay reproducible.
include(FetchContent)
FetchContent_Declare(
  DPF
  GIT_REPOSITORY https://github.com/DISTRHO/DPF.git
  GIT_TAG        4238e1c7f0351bbe488d79f0899c540543ac7583
  GIT_SUBMODULES_RECURSE TRUE
)
FetchContent_MakeAvailable(DPF)

# --- Mirror a mono plugin's output to both device channels ---
# DPF's native audio backend (used on macOS and Windows, and on Linux when no
# JACK server is running) opens a mono plugin's output device with just its
# one channel, so the standalone app is only heard on the left. DPF has no
# option for this, so apply a small patch to the fetched, pinned DPF checkout
# that opens the device in stereo when it has at least two output channels and
# copies the processed mono signal to the right channel. Plugins and real JACK
# are unaffected - this only changes the RtAudio fallback.
#
# --ignore-whitespace keeps the patch applying when a Windows checkout has
# turned the .patch file's LF line endings into CRLF (Git's default
# core.autocrlf=true); .gitattributes keeps fresh checkouts LF too. The
# reverse check makes re-configuring an already patched tree a no-op.
#
# dpf-input-device-lost.patch: on macOS, RtAudio crashed when the input went
# away while running (e.g. unplugging the interface of an aggregate device).
# It now feeds silence until the input is back.
foreach(_ampforge_dpf_patch_name IN ITEMS dpf-mono-output dpf-input-device-lost)
  set(_ampforge_dpf_patch "${CMAKE_CURRENT_SOURCE_DIR}/cmake/patches/${_ampforge_dpf_patch_name}.patch")
  execute_process(COMMAND git apply --ignore-whitespace --reverse --check "${_ampforge_dpf_patch}"
    WORKING_DIRECTORY "${dpf_SOURCE_DIR}" RESULT_VARIABLE _ampforge_dpf_patched OUTPUT_QUIET ERROR_QUIET)
  if(NOT _ampforge_dpf_patched EQUAL 0)
    execute_process(COMMAND git apply --ignore-whitespace "${_ampforge_dpf_patch}"
      WORKING_DIRECTORY "${dpf_SOURCE_DIR}" RESULT_VARIABLE _ampforge_dpf_patched)
    if(NOT _ampforge_dpf_patched EQUAL 0)
      message(FATAL_ERROR "Could not apply ${_ampforge_dpf_patch}")
    endif()
  endif()
endforeach()

# --- Fetch NeuralAmpModelerCore the same way, for the chain plugin's NAM block ---
# NeuralAmpModelerCore itself uses two git submodules (Dependencies/eigen and
# Dependencies/AudioDSPTools), but only Eigen is actually used by the core DSP
# library (AudioDSPTools is only needed by its own render/benchmark tools, which
# we don't build) - so GIT_SUBMODULES is scoped to just that one path instead of
# a full recursive submodule checkout.
#
# Deliberately FetchContent_Populate() rather than FetchContent_MakeAvailable():
# MakeAvailable would add_subdirectory() into NeuralAmpModelerCore's own
# CMakeLists.txt, which unconditionally builds its tools/ executables - one of
# which (render) needs Dependencies/AudioDSPTools, which we intentionally didn't
# fetch. We don't use NAM's own CMake build at all (see the manual nam_core
# target below), so Populate() - fetch the source, run none of its CMake - is
# exactly what's needed here.
FetchContent_Declare(
  NeuralAmpModelerCore
  GIT_REPOSITORY https://github.com/sdatkinson/NeuralAmpModelerCore.git
  GIT_TAG        3cde95c354d5ba6da01316cad90b05cfc4855053
  GIT_SUBMODULES "Dependencies/eigen"
)
FetchContent_GetProperties(NeuralAmpModelerCore)
if(NOT neuralampmodelercore_POPULATED)
  FetchContent_Populate(NeuralAmpModelerCore)
endif()

# NeuralAmpModelerCore doesn't provide its own CMake library target anyway -
# its own tools/CMakeLists.txt builds its executables by globbing
# NAM/*.cpp + NAM/*/*.cpp directly, so we do the same and wrap it in a lib
# the chain plugin links against.
#
# OBJECT, not STATIC: each supported architecture (WaveNet, ConvNet, LSTM,
# Linear, the A2 SlimmableContainer, ...) self-registers its .nam config
# parser via a file-scope static object's constructor (see e.g.
# NAM/container.cpp's `_register_SlimmableContainer`) - nothing else in the
# program calls a function from that translation unit directly. A real
# STATIC library only pulls in the .o files a linker pass finds it actually
# needs to resolve a symbol, so every one of those self-registering .o files
# would get silently dropped and their models would fail to load at runtime
# ("No config parser registered for architecture: ...") despite the build
# succeeding cleanly. OBJECT libraries don't have that problem - CMake
# passes their .o files straight through to whatever links this target,
# the same as if they were that target's own sources, so nothing gets
# eliminated for being "unreferenced".
file(GLOB NAM_SOURCES_TOP "${neuralampmodelercore_SOURCE_DIR}/NAM/*.cpp")
file(GLOB NAM_SOURCES_SUB "${neuralampmodelercore_SOURCE_DIR}/NAM/*/*.cpp")
add_library(nam_core OBJECT ${NAM_SOURCES_TOP} ${NAM_SOURCES_SUB})
target_include_directories(nam_core PUBLIC
  "${neuralampmodelercore_SOURCE_DIR}"
  "${neuralampmodelercore_SOURCE_DIR}/Dependencies/eigen"
  "${neuralampmodelercore_SOURCE_DIR}/Dependencies/nlohmann")
# AmpForge's DSP pipeline is float, not NAM's default double.
target_compile_definitions(nam_core PUBLIC NAM_SAMPLE_FLOAT)
# NAM requires C++20 - scoped to this target (and whatever links it) only, so
# plugins 01-03 stay on the compiler's default standard.
target_compile_features(nam_core PUBLIC cxx_std_20)
# nam_core is a static library that ends up linked into several different
# final shared objects (one .so per plugin format) as well as the jack
# standalone executable. GCC's default TLS model optimization guesses
# "local-exec" for internal-linkage thread_local variables (NAM/dsp.cpp has
# one, gPrewarmOnResetDefault), which only works when the variable ends up
# directly in the final executable - linking that into a -shared target then
# fails ("local-exec is incompatible with -shared"). global-dynamic always
# works regardless of the final link target, at a small TLS-access cost that
# doesn't matter here (it's only touched when changing the prewarm-on-reset
# default, never per-sample on the audio thread).
if(NOT MSVC)
  target_compile_options(nam_core PRIVATE -ftls-model=global-dynamic)
endif()
# nam_core also needs to be position-independent: without -fPIC, GCC assumes
# internal-linkage code (like the thread_local above) will only ever end up
# in the main executable and silently downgrades it to the local-exec TLS
# model regardless of -ftls-model - which is what actually caused the link
# failure above (-ftls-model alone wasn't enough).
set_target_properties(nam_core PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_subdirectory(plugins/01-gain)
add_subdirectory(plugins/02-amp)
add_subdirectory(plugins/03-screamer)
add_subdirectory(plugins/04-chain)

# --- Unit tests for core/ (on by default, `ctest` to run) ---
# These only cover the header-only DSP, so they add one small executable
# and a couple of seconds to a full build - worth it by default, since a
# build with no tests is exactly how a NaN-producing block reaches a
# release. Configure with -DAMPFORGE_BUILD_TESTS=OFF to skip them.
option(AMPFORGE_BUILD_TESTS "Build the core/ DSP unit tests" ON)
if(AMPFORGE_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
