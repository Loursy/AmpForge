# macOS signing and notarization runbook

This is the unblocking checklist for the last hard 1.0 requirement. Nothing
here can be done without a paid Apple Developer account; the code and CI are
otherwise ready.

## Why it matters

The current macOS zip is unsigned and unnotarized. On first launch macOS
quarantines it and shows "cannot be opened because the developer cannot be
verified" (or "is damaged"), which the README works around with
`xattr -dr com.apple.quarantine`. That's acceptable for a 0.x release but
not for 1.0: it trains users to bypass Gatekeeper, and some hosts refuse
unsigned plugins outright.

## What you need

- An **Apple Developer Program** membership (paid, yearly).
- A **Developer ID Application** certificate (signs the binaries) and a
  **Developer ID Installer** certificate (signs a `.pkg`, if you ship one).
- The certificate exported as a password-protected `.p12`.
- An app-specific password for the Apple ID, or an App Store Connect API
  key, for `notarytool`.

Do not commit any of these. They belong in GitHub Actions secrets or a
local keychain.

## Shape of the release

There are two options, and the choice changes the release asset name:

1. **Signed zip (smallest change).** Sign every Mach-O file in the zip,
   notarize the zip, and keep the existing
   `AmpForge-<version>-macos.zip` asset name. The notarization ticket
   cannot be stapled to a zip, so Gatekeeper checks online on first launch.
   Offline machines still fail until they've been online once.
2. **Signed and stapled `.pkg` (recommended for 1.0).** Sign the
   binaries, build a component package with `pkgbuild`, sign it with the
   Developer ID Installer certificate, notarize it, and staple the ticket.
   Gatekeeper can verify it offline. This requires changing
   `installer/macos/package.sh` and the update checker's asset name; do
   both in the same release that switches, never half-way.

The rest of this document assumes option 1 first, then shows the extra
steps for option 2.

## Local dry run

```bash
# 1. Sign every binary in the extracted release layout. DPF plugins are
#    bundles of Mach-O files, so signing only the top-level .vst3 is not
#    enough - use --deep or enumerate them. --options runtime is required
#    for notarization; --timestamp is required for a long-lived signature.
IDENTITY="Developer ID Application: Your Name (TEAMID)"
find build-macos/bin -type f \( -perm -111 -o -name '*.dylib' \) -print0 |
  while IFS= read -r -d '' f; do
    codesign --force --timestamp --options runtime \
      --sign "$IDENTITY" "$f"
  done

# 2. Verify before notarizing - notarytool rejects an invalid signature,
#    but the error is much less specific than codesign's.
codesign --verify --deep --strict --verbose=2 build-macos/bin/ampforge_main
codesign --verify --deep --strict --verbose=2 build-macos/bin/ampforge_main.vst3

# 3. Zip the same layout package.sh produces.
ditto -c -k --keepParent build-macos/AmpForge-0.6.0-macos \
  build-macos/AmpForge-0.6.0-macos.zip

# 4. Notarize and wait. `notarytool` needs a credential profile; create one
#    once with `xcrun notarytool store-credentials ampforge-notary`.
xcrun notarytool submit build-macos/AmpForge-0.6.0-macos.zip \
  --keychain-profile ampforge-notary --wait

# 5. Inspect the result even when the command exits 0.
xcrun notarytool log <submission-id> --keychain-profile ampforge-notary

# 6. Check what Gatekeeper will conclude.
spctl --assess --type execute --verbose=4 build-macos/bin/ampforge_main
```

## Option 2: notarized and stapled .pkg

After signing the binaries as above, build a package whose payload lands at
the real system paths - `pkgbuild --root <release dir>` would install the
zip's `bin/`, `install.sh` and notices into `/` verbatim, so stage the
intended layout first:

```bash
STAGE="$RUNNER_TEMP/ampforge-pkgroot"
mkdir -p "$STAGE/usr/local/bin" \
         "$STAGE/Library/Audio/Plug-Ins/VST3" \
         "$STAGE/Library/Audio/Plug-Ins/CLAP" \
         "$STAGE/Library/Audio/Plug-Ins/LV2"

install -m 755 build-macos/AmpForge-0.6.0-macos/bin/ampforge_main \
  "$STAGE/usr/local/bin/ampforge"
cp -R build-macos/AmpForge-0.6.0-macos/bin/ampforge_main.vst3 \
      "$STAGE/Library/Audio/Plug-Ins/VST3/"
cp -R build-macos/AmpForge-0.6.0-macos/bin/ampforge_main.clap \
      "$STAGE/Library/Audio/Plug-Ins/CLAP/"
cp -R build-macos/AmpForge-0.6.0-macos/bin/ampforge_main.lv2 \
      "$STAGE/Library/Audio/Plug-Ins/LV2/"

# Sign again after staging: copying into a new location can break a
# signature that was applied to the release layout.
find "$STAGE" -type f \( -perm -111 -o -name '*.dylib' \) -print0 |
  while IFS= read -r -d '' f; do
    codesign --force --timestamp --options runtime --sign "$IDENTITY" "$f"
  done

pkgbuild --root "$STAGE" \
         --identifier com.ampforge.pkg \
         --version 0.6.0 \
         build-macos/AmpForge-0.6.0-macos.pkg

productsign --sign "Developer ID Installer: Your Name (TEAMID)" \
  build-macos/AmpForge-0.6.0-macos.pkg \
  build-macos/AmpForge-0.6.0-macos-signed.pkg

xcrun notarytool submit build-macos/AmpForge-0.6.0-macos-signed.pkg \
  --keychain-profile ampforge-notary --wait

xcrun stapler staple build-macos/AmpForge-0.6.0-macos-signed.pkg
spctl --assess --type install --verbose=4 build-macos/AmpForge-0.6.0-macos-signed.pkg
```

A system-wide `/Library/Audio/Plug-Ins` install needs admin rights, which
is normal for a `.pkg`; the existing zip/`install.sh` path stays per-user.
Ship the signed `.pkg` plus its `.sha256`. Update
`plugins/04-chain/UpdateChecker.cpp`'s macOS asset name and the README
before the first release that uses `.pkg`, so the in-app dialog doesn't
link to a file that no longer exists.

## Wiring it into `macos-build.yml`

Add the certificate and notarization credentials as repository secrets:

| Secret | Contents |
| --- | --- |
| `MACOS_CERT_P12` | base64 of the Developer ID Application `.p12` |
| `MACOS_CERT_PASSWORD` | password for that `.p12` |
| `APPLE_ID` | Apple ID email |
| `APPLE_TEAM_ID` | 10-character team ID |
| `APPLE_APP_PASSWORD` | app-specific password for notarization |
| `MACOS_INSTALLER_CERT_P12` | only for option 2 |
| `MACOS_INSTALLER_CERT_PASSWORD` | only for option 2 |

Then, between the build and the upload steps:

```yaml
      - name: Import signing certificate
        env:
          CERT_P12: ${{ secrets.MACOS_CERT_P12 }}
          CERT_PASSWORD: ${{ secrets.MACOS_CERT_PASSWORD }}
        run: |
          KEYCHAIN="$RUNNER_TEMP/ampforge-signing.keychain-db"
          echo "$CERT_P12" | base64 --decode > "$RUNNER_TEMP/cert.p12"
          security create-keychain -p "" "$KEYCHAIN"
          security set-keychain-settings -lut 21600 "$KEYCHAIN"
          security unlock-keychain -p "" "$KEYCHAIN"
          security import "$RUNNER_TEMP/cert.p12" -k "$KEYCHAIN" \
            -P "$CERT_PASSWORD" -T /usr/bin/codesign
          security set-key-partition-list -S apple-tool:,apple: -k "" "$KEYCHAIN"
          security list-keychains -d user -s "$KEYCHAIN" $(security list-keychains -d user | tr -d '"')

      - name: Sign, notarize and staple
        env:
          APPLE_ID: ${{ secrets.APPLE_ID }}
          APPLE_TEAM_ID: ${{ secrets.APPLE_TEAM_ID }}
          APPLE_APP_PASSWORD: ${{ secrets.APPLE_APP_PASSWORD }}
        run: |
          # ... the codesign/notarytool steps above, with the identity read
          # from `security find-identity -v -p codesigning`.
```

Keep the step gated on `startsWith(github.ref, 'refs/tags/v')` until the
certificate path is proven, so pull requests don't need the secrets; but
run it manually with `workflow_dispatch` once before trusting it.

## First-run verification (must do before 1.0)

On a clean macOS machine or VM, signed out of the developer account:

1. Download the asset through a browser (not curl) so it gets quarantined.
2. Double-click / extract it. No "unidentified developer" dialog should
   appear.
3. Load the VST3 into Reaper and the AU/VST3 into another host; both should
   appear without a Gatekeeper warning.
4. Run the standalone, open its audio panel, and confirm audio passes.
5. Run `spctl --assess --type execute -vv <binary>` and
   `codesign --verify --deep --strict <bundle>`; both should pass.
6. If option 2: unplug the network, double-click the `.pkg`, and confirm
   it installs - that proves the stapled ticket works offline.

## Gotchas

- **Sign after packaging, not before.** Copying files into the release
  layout rewrites bundle metadata; signing the build tree and then copying
  invalidates signatures on some layouts.
- **Don't strip after signing.** It invalidates the signature; strip before
  `codesign`, or ship RelWithDebInfo as the current build does.
- **`--deep` is for verification, not for signing.** Sign each Mach-O;
  `--deep` during signing is deprecated and silently misses nested code in
  some bundles.
- **A zip can't be stapled.** If offline first-run matters, ship a `.pkg`.
- **Notarization is not the same as signing.** A signed-but-unnotarized
  build still trips Gatekeeper; both steps are required.
- **Homebrew cask and Gatekeeper.** Once notarized, the cask in
  [packaging/homebrew](../packaging/homebrew/Casks/ampforge.rb) can drop its
  quarantine-clearing preflight, and homebrew-cask (not just a custom tap)
  becomes a realistic channel. Update both in the same release.

## When this is done

- Bump to `1.0.0` only after the checklist above and the other items in
  README's Project status are closed.
- Record the certificate/team in the release notes so a future maintainer
  knows which identity signed a given build.
- Keep publishing the `.sha256` next to whichever asset is shipped; the
  in-app updater verifies it before replacing the Linux executable, and
  package manifests use it too.
