# The window icon, as opposed to the .exe icon: Windows wants an icon for the
# standalone's window class too. pugl registers its window class with
# LoadIcon(NULL, IDI_APPLICATION), so without this the taskbar shows the
# generic "application window" glyph even though the executable carries our
# own icon (the .rc below). DGL has a hook for exactly this: when
# DGL_WINDOWS_ICON_ID is defined it loads that numeric icon resource from the
# executable on PUGL_REALIZE and installs it as the window class's icon
# (dgl/src/WindowPrivateData.cpp). It only runs for windows that are not
# embedded in a host, i.e. the standalone - plugin editors are unaffected.
# It is a directory-wide definition rather than a target one because DGL is
# compiled once into a shared dgl-* library, before any of the plugin targets
# exist. Keep the id in sync with "#define IDI_ICON1" in resources/ampforge.rc.
if(WIN32)
  add_compile_definitions(DGL_WINDOWS_ICON_ID=1)
endif()

dpf_add_plugin(ampforge_main
  TARGETS jack lv2 vst3 clap
  USE_FILE_BROWSER
  FILES_DSP
    ChainPlugin.cpp
  FILES_UI
    ChainUI.cpp
    UpdateChecker.cpp
    StandaloneAudioFallback.cpp
    Tone3000.cpp)

target_include_directories(ampforge_main PUBLIC "." "../../core")

# The running app's version (shown in the update dialog and compared against
# the latest GitHub release). Release CI passes the git tag through
# AMPFORGE_VERSION so a tagged build reports exactly its tag; a plain local
# build falls back to the default in the root CMakeLists.
target_compile_definitions(ampforge_main-ui PRIVATE
  AMPFORGE_VERSION="${AMPFORGE_VERSION}"
  AMPFORGE_TONE3000_CLIENT_ID="${AMPFORGE_TONE3000_CLIENT_ID}")

# Tone3000.cpp opens a one-shot loopback socket for the OAuth redirect. On
# Windows that lives in winsock, which nothing else in the tree pulls in;
# on macOS/Linux the socket calls are already in libc, so there is nothing
# to add there. PUBLIC on the UI target is what carries the dependency to
# every format's final binary (jack/vst3/clap/lv2 all link the UI static
# library).
if(WIN32)
  target_link_libraries(ampforge_main-ui PUBLIC ws2_32)
endif()

# Standalone-only audio settings bridge. Compiling this into the jack target
# (and nowhere else) is what lets the shared UI show a real Audio panel in
# the standalone app while the VST3/LV2/CLAP builds keep the weak
# "not available" fallbacks - see StandaloneAudio.hpp's comment.
if(TARGET ampforge_main-jack)
  target_sources(ampforge_main-jack PRIVATE StandaloneAudioHooks.cpp)
  # The app icon. DPF has no notion of a Windows resource script, so the
  # standalone executable just carries one itself; the plugin formats get
  # nothing, because there the host draws the plugin's own artwork. windres
  # resolves the .ico name through the include path rather than relative to
  # the .rc, so the resources directory has to be listed here too.
  if(WIN32)
    target_sources(ampforge_main-jack PRIVATE resources/ampforge.rc)
    target_include_directories(ampforge_main-jack PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/resources")
    # windres emits no dependency file for the .ico it embeds, so without this
    # a regenerated icon would not re-link the executable: ninja sees the .rc
    # unchanged and happily keeps the old bitmap in the binary.
    set_source_files_properties(resources/ampforge.rc PROPERTIES
      OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/resources/ampforge.ico")
  endif()
  # The bridge dlopen()s libjack directly (see StandaloneAudioHooks.cpp)
  # instead of using DPF's jackbridge, which would silently fall back to a
  # second native audio stream when no JACK server is running.
  if(UNIX AND NOT APPLE AND CMAKE_DL_LIBS)
    target_link_libraries(ampforge_main-jack PRIVATE ${CMAKE_DL_LIBS})
  endif()
endif()

# dpf_add_plugin() compiles FILES_DSP once into an ampforge_main-dsp target
# that every format target (jack/lv2/vst3/clap) links against, so NAM only
# gets compiled once here, not once per format - but despite its name,
# dpf__add_static_library() (DPF-plugin.cmake) makes ampforge_main-dsp a
# real STATIC archive, not an OBJECT library. nam_core's OBJECT-ness (see
# the root CMakeLists.txt's comment on it) only protects its self-
# registering translation units (NAM/container.cpp etc.) from being pruned
# by the *first* archiving step - their .o files still end up bundled
# inside libampforge_main-dsp.a itself, which is a second, ordinary STATIC
# archive. When *that* archive is linked into each format's final .so, the
# exact same "linker only pulls in .o files it can prove are needed"
# pruning happens all over again at this outer layer, silently dropping
# every self-registering NAM .o a second time - verified by adding trace
# logging to NamBlock::loadModel() and watching it fail with "No config
# parser registered for architecture: SlimmableContainer" (A2 models; other
# architectures, e.g. LSTM, aren't referenced by name in AmpForge code
# either, so they'd fail identically depending on which their .o happens to
# land relative to symbols that *are* referenced) despite the build itself
# succeeding cleanly and nam_core being wired up correctly.
#
# CMake 3.24's LINK_LIBRARY WHOLE_ARCHIVE feature exists for exactly this -
# it forces every .o a library contains into the final link regardless of
# whether anything visibly references it, and (unlike hand-written
# -Wl,--whole-archive/-Wl,--no-whole-archive) CMake guarantees the platform-
# correct flags land bracketing just this one archive, not stray onto
# whatever static libraries happen to link nearby.
#
# It has to be applied at each *consumer* of ampforge_main-dsp, not
# declared once on ampforge_main-dsp's own INTERFACE pointing at itself -
# tried that first, and CMake silently drops a library's LINK_LIBRARY
# reference to itself (verified: it never made it into the generated
# build.ninja at all, whole-archive or otherwise). So this names each
# format target dpf_add_plugin() creates above by hand instead - jack's
# executable is "${NAME}-jack" (dpf__build_jack, DPF-plugin.cmake), the
# other three are "${NAME}-<format>" (dpf__build_lv2/vst3/clap). Guarded
# with if(TARGET ...) since dpf_add_plugin() only creates the targets
# actually listed in TARGETS above, and to stay harmless if a future DPF
# version renames one of them.
target_link_libraries(ampforge_main-dsp PUBLIC nam_core)
if(CMAKE_VERSION VERSION_LESS "3.24")
  message(WARNING
    "CMake ${CMAKE_VERSION} < 3.24: can't apply the LINK_LIBRARY "
    "WHOLE_ARCHIVE workaround for NAM's self-registering architectures "
    "(NAM/container.cpp etc.) - .nam files using those architectures "
    "(e.g. the A2 SlimmableContainer) will fail to load at runtime with "
    "\"No config parser registered for architecture: ...\" even though "
    "this build succeeds. Upgrade CMake to 3.24+ to fix.")
else()
  foreach(_ampforge_main_consumer IN ITEMS
      ampforge_main-jack ampforge_main-lv2 ampforge_main-vst3 ampforge_main-clap)
    if(TARGET ${_ampforge_main_consumer})
      target_link_libraries(${_ampforge_main_consumer} PRIVATE
        "$<LINK_LIBRARY:WHOLE_ARCHIVE,ampforge_main-dsp>")
    endif()
  endforeach()
endif()
