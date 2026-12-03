; AmpForge Windows installer.
;
; Packages the VST3/CLAP/LV2 binaries and the standalone app produced by the
; mingw-w64 cross-compile (see cmake/toolchain-mingw64.cmake) into a real,
; double-clickable Setup.exe - installing each plugin format into the same
; standard per-machine locations a Windows DAW/host already scans, instead of
; a Windows user having to manually copy plugin folders into Program Files
; themselves. The standalone app is installed under the uninstaller's own
; folder (with a Start Menu shortcut) since it has no format-specific scan
; path of its own.
;
; Build (from the repo root, after the cross-compile build in
; build-windows/ already exists) - installer/windows/build.sh does both
; steps in one go, and is what CI (.github/workflows/windows-build.yml)
; runs too:
;   makensis installer/windows/ampforge.nsi
; Output: build-windows/AmpForge-<version>-Setup.exe

!include "MUI2.nsh"

!define PRODUCT_NAME "AmpForge"
; Bump this by hand alongside installer/linux/package.sh's own VERSION
; default and the git tag, every time a release goes out - keeps a plain
; `makensis installer/windows/ampforge.nsi` (no override) doing the right
; thing. installer/windows/build.sh and CI instead pass the real version
; via `makensis -DPRODUCT_VERSION=x.y.z ...` (derived from the git tag on
; a release), which this !ifndef lets take precedence over the hardcoded
; fallback below - same VERSION-env-var-with-a-fallback pattern
; installer/linux/package.sh uses.
!ifndef PRODUCT_VERSION
!define PRODUCT_VERSION "0.6.0"
!endif
!define PRODUCT_WEB_SITE "https://github.com/Loursy/AmpForge"
!define BUILD_DIR "..\..\build-windows\bin"
!define UNINSTALL_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\AmpForge"

Name "${PRODUCT_NAME} ${PRODUCT_VERSION}"
OutFile "..\..\build-windows\AmpForge-${PRODUCT_VERSION}-Setup.exe"
; Not a user-chosen install location - each component below has its own
; fixed, standard-scan-path destination (Program Files\Common Files\...).
; This is only where the uninstaller itself and its registry entry live.
InstallDir "$COMMONFILES64\AmpForge"
RequestExecutionLevel admin

!define MUI_ABORTWARNING

Function .onInit
  ; Write to the real (64-bit) registry view, not WOW6432Node - matches
  ; the 64-bit-only mingw-w64 toolchain this project cross-compiles with.
  SetRegView 64
FunctionEnd

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "..\..\LICENSE"
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"

Section "VST3 Plugin" SecVST3
  SectionIn RO
  SetOutPath "$COMMONFILES64\VST3\ampforge_main.vst3"
  File /r "${BUILD_DIR}\ampforge_main.vst3\*"
SectionEnd

Section "CLAP Plugin" SecCLAP
  SetOutPath "$COMMONFILES64\CLAP"
  File "${BUILD_DIR}\ampforge_main.clap"
SectionEnd

Section "LV2 Plugin" SecLV2
  SetOutPath "$COMMONFILES64\LV2\ampforge_main.lv2"
  File /r "${BUILD_DIR}\ampforge_main.lv2\*"
SectionEnd

Section "Standalone App" SecStandalone
  ; DPF's jack target is the standalone app on every platform; on Windows it
  ; uses RtAudio's WASAPI backend (see DPF's jackbridge), so no extra audio
  ; runtime needs installing. Renamed here because "ampforge_main.exe" is a
  ; build-system name, not something a user should see in the Start Menu.
  SetOutPath "$INSTDIR"
  File "/oname=AmpForge.exe" "${BUILD_DIR}\ampforge_main.exe"
  CreateDirectory "$SMPROGRAMS\AmpForge"
  CreateShortCut "$SMPROGRAMS\AmpForge\AmpForge.lnk" "$INSTDIR\AmpForge.exe"
SectionEnd

Section -Uninstaller
  SetOutPath "$INSTDIR"
  ; DPF and what it bundles (pugl, NanoVG, a fallback font, CLAP/LV2
  ; headers) are compiled directly into the plugin binaries above -
  ; their permissive licenses require this notice to travel with them.
  File "..\..\THIRD-PARTY-NOTICES.md"
  WriteUninstaller "$INSTDIR\Uninstall.exe"
  WriteRegStr HKLM "${UNINSTALL_KEY}" "DisplayName" "${PRODUCT_NAME}"
  WriteRegStr HKLM "${UNINSTALL_KEY}" "DisplayVersion" "${PRODUCT_VERSION}"
  WriteRegStr HKLM "${UNINSTALL_KEY}" "UninstallString" "$\"$INSTDIR\Uninstall.exe$\""
  WriteRegStr HKLM "${UNINSTALL_KEY}" "URLInfoAbout" "${PRODUCT_WEB_SITE}"
  WriteRegDWORD HKLM "${UNINSTALL_KEY}" "NoModify" 1
  WriteRegDWORD HKLM "${UNINSTALL_KEY}" "NoRepair" 1
SectionEnd

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SecVST3} "Installs the VST3 plugin to Program Files\Common Files\VST3 (Reaper, and most other VST3 hosts)."
  !insertmacro MUI_DESCRIPTION_TEXT ${SecCLAP} "Installs the CLAP plugin to Program Files\Common Files\CLAP (Reaper, Bitwig, and other CLAP hosts)."
  !insertmacro MUI_DESCRIPTION_TEXT ${SecLV2} "Installs the LV2 plugin to Program Files\Common Files\LV2 (Carla and other LV2 hosts)."
  !insertmacro MUI_DESCRIPTION_TEXT ${SecStandalone} "Installs the standalone app with a Start Menu shortcut. Uses your Windows default input/output devices (change them in Windows Sound settings, then restart AmpForge)."
!insertmacro MUI_FUNCTION_DESCRIPTION_END

Function un.onInit
  SetRegView 64
FunctionEnd

Section "Uninstall"
  RMDir /r "$COMMONFILES64\VST3\ampforge_main.vst3"
  Delete "$COMMONFILES64\CLAP\ampforge_main.clap"
  RMDir /r "$COMMONFILES64\LV2\ampforge_main.lv2"
  Delete "$INSTDIR\AmpForge.exe"
  Delete "$SMPROGRAMS\AmpForge\AmpForge.lnk"
  RMDir "$SMPROGRAMS\AmpForge"
  Delete "$INSTDIR\Uninstall.exe"
  Delete "$INSTDIR\THIRD-PARTY-NOTICES.md"
  RMDir "$INSTDIR"
  DeleteRegKey HKLM "${UNINSTALL_KEY}"
SectionEnd
