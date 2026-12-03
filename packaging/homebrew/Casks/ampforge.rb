cask "ampforge" do
  version "0.6.0"
  # Replace with the digest from the release's
  # AmpForge-<version>-macos.zip.sha256 before publishing.
  sha256 "REPLACE_WITH_RELEASED_ZIP_SHA256"

  url "https://github.com/Loursy/AmpForge/releases/download/v#{version}/AmpForge-#{version}-macos.zip"
  name "AmpForge"
  desc "Guitar amp simulator plugin and standalone app (VST3, CLAP, LV2)"
  homepage "https://github.com/Loursy/AmpForge"

  # GPL-3.0-or-later, same as the repository. Homebrew cask's own metadata
  # accepts SPDX identifiers here.
  license "GPL-3.0-or-later"

  # The zip unpacks to the same layout installer/macos/package.sh builds:
  # a bin/ directory with the standalone and three plugin bundles.
  binary "bin/ampforge_main", target: "ampforge"

  artifact "bin/ampforge_main.vst3",
           target: "~/Library/Audio/Plug-Ins/VST3/ampforge_main.vst3"
  artifact "bin/ampforge_main.clap",
           target: "~/Library/Audio/Plug-Ins/CLAP/ampforge_main.clap"
  artifact "bin/ampforge_main.lv2",
           target: "~/Library/Audio/Plug-Ins/LV2/ampforge_main.lv2"

  zap trash: [
    "~/Library/Audio/Plug-Ins/VST3/ampforge_main.vst3",
    "~/Library/Audio/Plug-Ins/CLAP/ampforge_main.clap",
    "~/Library/Audio/Plug-Ins/LV2/ampforge_main.lv2",
    "~/.local/bin/ampforge_main",
    "~/.config/ampforge",
  ]

  # curl downloads don't normally get a quarantine attribute, but a
  # cask-managed upgrade can inherit one from an earlier manual download.
  # Clearing it here covers both the first install and upgrades; the
  # caveat below repeats the manual command as a fallback.
  preflight do
    system_command "/usr/bin/xattr",
                   args: ["-dr", "com.apple.quarantine", staged_path],
                   must_succeed: false
  end

  caveats <<~EOS
    AmpForge is not notarized (the project has no paid Apple Developer
    account). If macOS still refuses to load it, clear the quarantine
    attribute and restart your host:

      xattr -dr com.apple.quarantine ~/Library/Audio/Plug-Ins

    Your presets live in ~/.config/ampforge and are shared by every plugin
    format and the standalone app, so uninstalling this cask doesn't touch
    them. Run `brew uninstall --zap --cask ampforge` to remove those too.
  EOS
end
