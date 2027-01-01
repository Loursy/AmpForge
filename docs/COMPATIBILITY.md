# Compatibility policy

This document is the contract behind "don't break people's projects". It
covers the two kinds of user data AmpForge persists - presets and host
session state - plus the parameter/program identities that data refers to.
Anything here changes only with a deliberate, documented migration.

The short version:

- **Parameters and programs are append-only.** Never renumber, reorder, or
  reuse an existing index or name.
- **Preset files are append-only too.** New parameters go at the end; the
  file format only changes with a version bump and a migration.
- **State keys are stable forever.** Add new keys, never rename or
  repurpose an old one.
- **Plugin identities never change.** The VST3/CLAP/LV2 URIs and IDs are
  permanent.

## Versioning

AmpForge uses semantic versioning. During `0.x`, a minor release may still
change behaviour or add/remove UI, but the rules below already apply to
user data: a preset or session saved by one `0.x` build must still load in
the next. `1.0` is a promise that the public surface is stable; it is not a
different persistence format.

`AMPFORGE_VERSION` in the root `CMakeLists.txt` is the single source of
truth for the running app's version. Release CI overrides it with the git
tag, and the standalone update checker compares against GitHub releases
using numeric major/minor/patch ordering.

## Parameters

Parameter indices are `enum class Parameters` in
`plugins/04-chain/ChainParameters.hpp` and are referenced by:

- host automation lanes,
- saved DAW sessions,
- every preset file,
- the `values[]` array in `ChainPresets.hpp`.

Rules:

1. **Append new parameters at the end only.** Inserting one shifts every
   value after it, silently corrupting old sessions and presets.
2. **Never remove or renumber one.** If a control is retired, leave its
   slot in place (and keep it out of the UI) rather than reusing the index.
3. **Keep the `kParamCount` contract.** Preset parsing reads until
   `ENDPRESET`, so old files with fewer values fill the missing trailing
   slots from `kBlankPresetValues`, and new files with extra values are
   still readable by older builds (which ignore the extras).
4. **Keep output-only parameters zeroed.** Input level, CPU load, tuner
   frequency, buffer size, and sample rate are live readings of the host's
   audio stream, not settings; they are excluded from save/export and from
   preset application so loading a preset can never freeze or override the
   real values shown in the UI.

## Preset files

Custom presets, factory overrides, and exported `.ampforgepreset` files all
use the same line-based format, implemented in
`plugins/04-chain/PresetFile.hpp` (DPF-free, so it has unit tests in
`tests/test_presetfile.cpp`) and called from
`ChainUI::parsePresetsFromStream()` / `ChainUI::writePresetsToFile()`:

```text
AMPFORGE-PRESETS 2
PRESET
My Preset Name
<value 0>
<value 1>
...
<value kParamCount-1>
ENDPRESET
```

- **No header = version 1.** Every build before 0.6 wrote this. It is still
  read exactly the same way.
- **Version 2 = the header above.** The grammar is unchanged; the header
  exists so a future format change can be detected and migrated instead of
  guessed at.
- **Header compatibility works both ways.** A 0.5-era build only looks for
  `PRESET`/`ENDPRESET` lines and ignores everything else, so it can read a
  version-2 file; a current build reads header-less version-1 files.
- **A newer-than-understood version is read-only.** If the header names a
  version this build does not know, the file is not parsed and, more
  importantly, it is never overwritten (`customPresetsReadOnly` /
  `factoryOverridesReadOnly`). The Save path shows a toast instead. This
  avoids the classic downgrade data loss where an old build reinterprets a
  newer grammar and saves the result back.
- **CRLF is tolerated on every platform.** A file exported on Windows and
  imported on Linux/macOS arrives with bare `\r`; `AmpForgePresetFile::readLine()` strips
  it so names stay clean and the sentinels still match.
- **Malformed values degrade to defaults.** A blank/garbled/non-finite
  value becomes the blank-preset default for that slot instead of `0` or
  `NaN`.
- **A truncated file is discarded.** A `PRESET` block without a matching
  `ENDPRESET` before EOF is dropped, so a crash mid-write cannot leave a
  bogus preset permanently in the list.

`hidden_presets.txt` is intentionally a bare list of names, one per line,
with no format header. A header would be counted as a hidden preset by
pre-0.6 builds. If its format ever needs to change, add a new file name and
migrate; do not add metadata to this file.

`preset_files.txt` records which NAM model and cabinet IR each preset was
saved with (see `PresetFiles.hpp`). It is optional: a preset without an
entry leaves the loaded files alone, and older builds ignore the file.

## Host session state

DAW sessions store plugin state as DPF key/value strings. Keys currently
include `cabinet_ir_path`, `nam_model_path`, and the transient
`preset_import_path` (see `ChainParameters.hpp`). Rules:

1. **Add keys, never rename or repurpose one.** A renamed key reads as
   absent in old sessions.
2. **A missing key must fall back to a sane default.** This is what makes
   opening an old session in a newer build work.
3. **Never remove a key you still need to read.** You may stop writing it,
   but keep reading it for at least one release cycle before dropping it.
4. **File paths are references, not data.** IR/NAM paths point at files on
   the user's machine; they are not embedded in the session or preset. A
   missing file must produce a visible error, not silence.
5. **TONE3000 downloads are just files.** They land in the user's library
   (`~/.config/ampforge/models` / `irs`), and only the chosen path is
   written to `nam_model_path` / `cabinet_ir_path`. The
   `<file>.ampforge.json` sidecar feeds the library UI; it is never
   required to open a session, and a missing sidecar must degrade to the
   filename and the file's own header.

## Plugin identity

The plugin URIs/IDs in each `DistrhoPluginInfo.h` (`DISTRHO_PLUGIN_URI`,
`DISTRHO_PLUGIN_HAS_UI`, format-specific IDs) are permanent. Hosts cache
plugins by these IDs; changing one looks like an entirely new plugin and
breaks existing projects. Renaming the display name is safe; changing the
ID is not.

## Factory preset programs

`kPresets` in `ChainPresets.hpp` is the host program list. Program indices
are persisted by hosts alongside automation. Appending new factory presets
at the end is safe. Reordering or removing an existing entry is a breaking
change - if a built-in preset must go away, keep its slot and mark it
hidden from the UI instead.

## Release artifacts and updates

- Asset names are part of the update contract:
  `AmpForge-<version>-linux-x86_64.tar.gz`, `AmpForge-<version>-macos.zip`,
  `AmpForge-<version>-Setup.exe`, each with a matching `.sha256` file.
- The standalone updater only auto-installs Linux x86_64 builds, and only
  after verifying the asset's SHA-256 against the release metadata (or the
  published `.sha256` fallback).
- Plugins never perform network checks. They update through the installer
  or a package manager. Package manifests (AUR, Homebrew, winget) pin the
  released version and digest; they are listed in
  [packaging/README.md](../packaging/README.md).

## Checklist for a change that touches persisted data

- [ ] New parameter appended at the end; no existing index moved.
- [ ] Old preset file still loads (fewer values filled from blank defaults).
- [ ] New preset file still loads in one older build if the grammar did not
      change; version bumped only if it did.
- [ ] New state keys are additive and old sessions still open.
- [ ] Plugin URI/ID unchanged.
- [ ] Factory program order unchanged (or the old slot kept).
- [ ] `docs/COMPATIBILITY.md` and the format comment in `ChainUI.cpp`
      updated if any rule above changed.
