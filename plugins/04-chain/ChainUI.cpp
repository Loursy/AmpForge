/*
 * AmpForge - Main Chain UI (Phase 10: visual overhaul)
 *
 * Visual/feel pass, on top of the Phase 9 functionality:
 *   - Animation smoothing is now delta-time based (uiIdle() measures real
 *     elapsed time via std::chrono instead of assuming a fixed tick rate),
 *     so easing speed no longer depends on how often the host calls
 *     uiIdle() - this is what was making transitions feel inconsistent/
 *     janky before.
 *   - Every knob now has an always-visible "LCD" value readout under it
 *     (e.g. "-6.2dB"), instead of a floating tooltip that only appeared
 *     while dragging. The readout brightens while the knob is actively
 *     being adjusted, but is always present.
 *   - Pedal cards, knobs and switches got a gloss/gradient/drop-shadow
 *     pass (rack-hardware look, closer to Guitar Rig) using NanoVG's
 *     linear/radial/box gradients: glossy accent-colored header plates,
 *     metallic knob faces with detent ticks, glowing LEDs on active
 *     switches, drop shadows under cards for depth.
 *   - Removing a pedal now fades/slides it out instead of popping it
 *     away instantly (mirrors the existing add-in animation).
 */

#include "DistrhoUI.hpp"
#include "DistrhoStandaloneUtils.hpp"
#include "ChainParameters.hpp"
#include "ChainPresets.hpp"
#include "StandaloneAudio.hpp"
#include "Tone3000.hpp"
#include "UpdateChecker.hpp"
#include "PresetFile.hpp"
#include "AmpBlock.hpp"
#include "AutotuneBlock.hpp"
#include "Biquad.hpp"
#include <vector>
#include <string>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <future>
#include <chrono>
#include <map>
#include <cctype>
#include <cstring>
#include <cstdint>

START_NAMESPACE_DISTRHO

using DGL_NAMESPACE::Color;
using DGL_NAMESPACE::kKeyBackspace;
using DGL_NAMESPACE::kKeyDelete;
using DGL_NAMESPACE::kKeyEnd;
using DGL_NAMESPACE::kKeyEnter;
using DGL_NAMESPACE::kKeyEscape;
using DGL_NAMESPACE::kKeyHome;
using DGL_NAMESPACE::kKeyLeft;
using DGL_NAMESPACE::kKeyRight;

// --- Text-field helpers (preset name editor) -----------------------------
// DPF's VST2/VST3 keyboard path fills CharacterInputEvent::character but
// leaves CharacterInputEvent::string empty (only pugl, used by the
// standalone app, fills the UTF-8 string). Older code appended ev.string
// directly, which made the preset name box silently accept nothing at all
// in VST hosts; these helpers let the UI recover the text from the Unicode
// code point instead.
static std::string utf8FromCodepoint(unsigned int cp)
{
    std::string out;
    if (cp < 0x80)
    {
        out += static_cast<char>(cp);
    }
    else if (cp < 0x800)
    {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    else if (cp < 0x10000)
    {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    else if (cp < 0x110000)
    {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    return out;
}

// Move over whole UTF-8 code points, not bytes - otherwise Backspace/arrow
// keys could split a Turkish/emoji character into invalid UTF-8.
static std::size_t previousUtf8Boundary(const std::string& s, std::size_t index)
{
    if (index == 0 || s.empty())
        return 0;
    if (index > s.size())
        index = s.size();

    --index;
    while (index > 0 && (static_cast<unsigned char>(s[index]) & 0xC0) == 0x80)
        --index;
    return index;
}

static std::size_t nextUtf8Boundary(const std::string& s, std::size_t index)
{
    if (index >= s.size())
        return s.size();

    ++index;
    while (index < s.size() && (static_cast<unsigned char>(s[index]) & 0xC0) == 0x80)
        ++index;
    return index;
}

// Length of the longest prefix of `s` that fits in `maxBytes` without
// cutting a multi-byte code point in half. The name field is capped at 40
// bytes, so without this a Turkish/emoji character landing exactly on the
// boundary would be stored as invalid UTF-8 and render as a broken glyph.
static std::size_t utf8PrefixLength(const std::string& s, std::size_t maxBytes)
{
    if (s.size() <= maxBytes)
        return s.size();

    std::size_t cut = maxBytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
        --cut;
    return cut;
}

// --- Base style ---
static const Color kColorBackground(16, 16, 20);
static const Color kColorPanel(26, 26, 32);
static const Color kColorHeaderBar(24, 24, 29);
static const Color kColorKnobTrack(48, 48, 56);
static const Color kColorOn(90, 220, 140);
static const Color kColorOff(80, 80, 90);
static const Color kColorRemove(230, 90, 100);
static const Color kColorTextPrimary(235, 235, 240);
static const Color kColorTextMuted(150, 150, 160);
static const Color kColorTextDark(20, 20, 24);
static const Color kColorTooltipBg(10, 10, 12);
static const Color kColorControlBar(22, 22, 27);
static const Color kColorButton(40, 40, 48);
static const Color kColorButtonAccent(90, 170, 255);
static const Color kColorDropdownBg(30, 30, 37);
static const Color kColorModalOverlay(0, 0, 0);
static const Color kColorModalBox(32, 32, 40);
static const Color kColorScrollbar(70, 70, 82);
// A cool, neutral steel tone for the Input panel - distinct from every
// pedal's own accent color, since Input is a utility trim stage rather
// than a tone-shaping effect.
static const Color kColorInputAccent(150, 165, 185);

// --- Layout constants ---
static constexpr float kTopBarHeight     = 52.0f;
static constexpr float kControlBarHeight = 44.0f;
static constexpr float kPaletteWidth     = 190.0f;
static constexpr float kPaletteItemH     = 42.0f;
// Reserved, unscrolled space at the bottom of the palette for its "Click
// or drag..." hint text - the row list above it is what actually scrolls
// (see paletteScrollOffset) once there are more pedal types than fit.
static constexpr float kPaletteFooterH   = 26.0f;
static constexpr float kRackTop          = kTopBarHeight + kControlBarHeight + 20.0f;
static constexpr float kModuleLeft       = kPaletteWidth + 20.0f;
static constexpr float kModuleHeaderH    = 42.0f;
static constexpr float kKnobAreaH        = 108.0f;
// kPedalCardH is the one shared "how tall is a pedal card" constant every
// card-height computation in this file uses (rack layout, scrolling,
// hit-testing, drag/drop) - kept singular on purpose, see
// rackModuleWidth()'s comment for why duplicating this formula caused real
// bugs before. No separate footswitch strip anymore - bypass is a compact
// rocker+LED toggle inside the header instead (see drawHeaderToggle()),
// out of the reorderable card body and 64px shorter per card, so the rack
// reads as more compact/stable overall.
static constexpr float kPedalCardH       = kModuleHeaderH + kKnobAreaH;
// Compact rocker-switch + LED toggle geometry (see drawHeaderToggle()).
static constexpr float kHeaderToggleW    = 30.0f;
static constexpr float kHeaderToggleH    = 16.0f;
// Widened from the original 16px so the cable connector drawn in this gap
// (see drawCableConnector()) has room to read clearly.
static constexpr float kModuleGap        = 24.0f;
static constexpr float kKnobRadius       = 22.0f;
static constexpr float kKnobSpacing      = 84.0f;
static constexpr float kKnobCenterYOffset = 50.0f; // header bottom -> knob center
static constexpr float kValueChipW       = 70.0f;
static constexpr float kValueChipH       = 18.0f;
static constexpr float kValueChipGap     = 8.0f;
static constexpr float kFileLoaderW      = 132.0f;
static constexpr float kFileLoaderH      = 28.0f;
static constexpr float kRemoveSize       = 16.0f;
static constexpr float kKnobDragSensitivity = 220.0f;
static constexpr float kValueAnimSpeed   = 16.0f; // 1/s, exponential ease for knob values
static constexpr float kModuleAnimSpeed  = 11.0f; // 1/s, exponential ease for card add/remove
// 1/s, exponential ease for a card gliding from the slot it just left (or
// was dropped at) into its new one - see moduleAnimOffset. Faster than the
// add/remove fade so a drag reorder feels snappy rather than floaty.
static constexpr float kModuleSlideSpeed = 18.0f;
// "Not on the rack" sentinel for a pre-reflow visual-Y snapshot; real card
// Ys are small finite numbers around the rack, never anywhere near this.
static constexpr float kNoVisualY        = -1.0e9f;
static constexpr float kDropdownAnimSpeed = 20.0f; // 1/s, exponential ease for the preset dropdown
static constexpr float kAnimSnapEpsilon  = 0.001f;
static constexpr float kDropdownRowH     = 28.0f;
static constexpr float kDragThreshold    = 6.0f;

// The standalone-only "Settings" button in the top bar (see
// drawTopBar()) and the audio panel it opens.
static constexpr float kAudioSettingsButtonW = 82.0f;
static constexpr float kAudioSettingsButtonH = 26.0f;
static constexpr float kAudioSettingsRefreshSec = 1.5f;
// Native standalone audio input request: total attempts and the pause
// between them when the device or the OS permission isn't ready yet.
static constexpr int kAudioInputAttempts = 4;
static constexpr float kAudioInputRetryDelaySec = 2.0f;
static constexpr float kAudioSettingsBoxW = 500.0f;
static constexpr float kAudioSettingsBoxH = 340.0f;
static constexpr float kAudioSettingsRowH = 44.0f;
static constexpr float kAudioSettingsRowsTop = 64.0f;

// The standalone-only "Updates" button/dialog. It sits to the left of the
// audio Settings button when both are visible; plugin builds show neither
// (they update through an installer/package manager, never the network).
static constexpr float kUpdateButtonW = 82.0f;
static constexpr float kUpdateButtonH = 26.0f;
static constexpr float kUpdateBoxW = 540.0f;
static constexpr float kUpdateBoxH = 300.0f;
static constexpr float kTopBarButtonsFromRight = 20.0f + 86.0f + 12.0f;

// The TONE3000 dialog and the small "TONE3000" button that opens it from the
// NAM and Cabinet cards (see drawTone3000CardButton()). The dialog is wider
// than the update one because the Library tab is a two-pane list + details
// view; the height leaves room for six model rows without scrolling.
static constexpr float kTone3000BoxW = 640.0f;
static constexpr float kTone3000BoxH = 470.0f;
static constexpr float kTone3000CardButtonW = 118.0f;
static constexpr float kTone3000RowH = 44.0f;
static constexpr float kTone3000LibraryRefreshSec = 2.5f;

// Sensible choices for the two stepper rows. Everything else is driven by
// whatever the audio server actually reports, so an unusual current value
// still shows up in the panel even if it isn't one of these.
static constexpr int kAudioBufferSizes[] = { 32, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 2048 };
static constexpr int kAudioSampleRates[] = { 44100, 48000, 88200, 96000, 176400, 192000 };

// Top-bar button geometry, shared by drawing and hit-testing so they can't
// drift apart. The CPU meter occupies the 86px right before width-20.
static void getUpdateButtonRect(float width, float& x, float& y)
{
    x = width - kTopBarButtonsFromRight - kUpdateButtonW;
    y = (kTopBarHeight - kUpdateButtonH) * 0.5f;
}

static void getAudioSettingsButtonRect(float width, float& x, float& y,
                                       bool updateButtonShown)
{
    const float right = width - kTopBarButtonsFromRight;
    // When the Updates button is present, Settings moves left to make room
    // (with an 8px gap); otherwise it keeps its original position.
    x = updateButtonShown
        ? right - kUpdateButtonW - 8.0f - kAudioSettingsButtonW
        : right - kAudioSettingsButtonW;
    y = (kTopBarHeight - kAudioSettingsButtonH) * 0.5f;
}

// Double-clicking a knob opens the same exact-value editor a click on its
// value chip does (see startKnobEdit()) - issue #4. Measured with
// steady_clock rather than the MouseEvent's own time field, which some
// hosts never fill in. Generous enough for a normal double-click, short
// enough that two deliberate adjustments don't get mistaken for one.
static constexpr double kKnobDoubleClickMs = 400.0;
// How far the pointer may travel between the two clicks and still count
// as a double-click rather than a click-drag followed by another click.
static constexpr float kKnobDoubleClickSlop = 5.0f;

// How far either side of the 4px-wide scrollbar a press still grabs it -
// a 4px target is far too small to hit comfortably with a mouse.
static constexpr float kScrollbarGrabSlopX = 6.0f;
static constexpr float kScrollbarW          = 4.0f;

// The reorderable pedal rack starts right at the top - the Input trim
// isn't one of the pedals (see kInputPedalIndex below), so it doesn't get
// a slot in that column at all anymore; it lives in the fixed right-hand
// sidebar column instead (see kInputPanelH/drawInputPanel() below).
static constexpr float kPedalRackTop     = kRackTop;
static constexpr float kMeterW           = 22.0f;

// The right-hand sidebar column: a fixed Input panel (Gain trim knob +
// peak meter - never scrolled/dragged, and now visually out of the
// reorderable rack entirely rather than just sitting above it) stacked
// above the Status panel (sample rate, buffer size, NAM model info) below
// it. Both share kSidebarWidth. kSidebarGap is the breathing room between
// the scrollable pedal rack and this column.
static constexpr float kSidebarWidth     = 200.0f;
static constexpr float kSidebarGap       = 20.0f;
static constexpr float kInputPanelH      = kModuleHeaderH + kKnobAreaH;
static constexpr float kStatusPanelTop   = kRackTop + kInputPanelH + kModuleGap;
// Shorter than before (320) now that the Input Level meter isn't
// duplicated here too - see drawStatusSidebar()'s comment.
static constexpr float kSidebarHeight    = 230.0f;

struct KnobDef
{
    const char* label;
    int paramIndex;
    float minVal;
    float maxVal;
    const char* unit;
    int decimals;
    bool asPercent;
    // When true, this knob's value is an index into kSyncDivisions
    // (ChainParameters.hpp) rather than a plain number - it's drawn and
    // edited the same way as any other knob, but the LCD readout shows
    // the division's label ("1/8", "1/4.", ...) instead of a formatted
    // number. Defaults to false for every existing entry above.
    bool isSyncDivision = false;
    // Same idea as isSyncDivision, but for ampforge::kAmpVoicings
    // (core/AmpBlock.hpp) instead - the Amp card's "Type" knob.
    bool isAmpType = false;
    // Same idea again, for ampforge::kScales (core/AutotuneBlock.hpp) -
    // the Autotune card's "Scale" knob - and for the 12 semitone names
    // (kNoteNames below) for its "Key" knob.
    bool isAutotuneScale = false;
    bool isAutotuneKey = false;
};

// Varies the card's enclosure silhouette - drawn by drawStompboxBody().
// Real proportions/height stay uniform across every pedal (see kPedalCardH's
// comment on why - the rack's drag/scroll/hit-test math all assumes one
// shared card height), so this is about corner treatment and top-plate
// styling, not overall size: enough to make each family of pedals read as
// visually distinct without touching layout.
enum class StompShape
{
    Standard, // classic stomp box - evenly rounded corners
    Mini,     // compact pedal - tighter corner radius, narrower top plate
    Wide,     // utility-box proportions - square-ish corners, full-width top plate
    Angled,   // wedge-topped enclosure, like a rocker/treadle pedal
    HexCut,   // chamfered top corners - a fancier boutique-pedal look
};

// The badge glyph drawn in the header, unique per effect type - see
// drawStompIcon(). Deliberately simple (a handful of NanoVG primitives
// each), not full illustrations - legible at the small size a header badge
// actually renders at.
enum class StompIcon
{
    None,
    Gate,
    Compressor,
    Wah,
    Overdrive,
    Distortion,
    AmpHead,
    Cabinet,
    Chorus,
    Phaser,
    Tremolo,
    Delay,
    Reverb,
    Neural,
    Autotune,
    DeEsser,
    Eq,
    Doubler,
    Harmonizer,
    Exciter,
};

struct PedalDef
{
    const char* name;
    int onParam;
    int bypassParam;
    int positionParam;
    // The pedal's canonical slot in the recommended signal chain, used to
    // place it when it's freshly added (see addPedalAtDefaultPosition()) -
    // kept as an explicit field, separate from this array's own index,
    // since new pedal types get appended at the end of this table (to keep
    // existing entries' indices stable) but may still belong earlier in
    // the actual recommended chain order.
    int defaultPosition;
    Color accent;
    std::vector<KnobDef> knobs;
    // When true, the card shows a "Load..." file-picker button (wired to
    // a DPF State key, since a file path can't be a plain Parameter)
    // instead of assuming every knob is enough - see stateKey below and
    // ChainPlugin.cpp's initState()/getState()/setState().
    bool hasFileLoader = false;
    const char* stateKey = nullptr;
    StompShape shape = StompShape::Standard;
    StompIcon icon = StompIcon::None;
    // The file-loader button's own placeholder text before anything's
    // been loaded (see drawFileLoaderButton()) - Cabinet and NAM both set
    // hasFileLoader, but load different kinds of files, so a single
    // hardcoded label doesn't fit both. Trailing field (after shape/icon)
    // so every existing positional initializer below stays valid as-is.
    const char* fileLoaderLabel = "Load File...";
    // True for pedals that only make sense on a voice, not a guitar
    // (currently just Autotune) - drives the palette's GUITAR/VOCAL
    // section split (see kPaletteRows below). Trailing field, same
    // reasoning as fileLoaderLabel above.
    bool isVocal = false;
    // When true, the card shows the EQ curve graph (see drawEqCurve())
    // instead of the generic knob row - a per-band Freq+Gain pair is a
    // single draggable point on a 2D graph, not two separate 1D knobs,
    // so it doesn't fit the shared KnobDef shape above at all. Currently
    // just the EQ pedal. Trailing field, same reasoning as isVocal above.
    bool hasEqCurve = false;
};

// clang-format off
static const PedalDef kPedalDefs[] =
{
    { "Noise Gate", kParamGateOn,     kParamGateBypass,     kParamGatePosition,  0, Color(130, 150, 210), {
        { "Thresh",  kParamGateThreshold, -80.0f, 0.0f,    "dB", 1, false },
        { "Attack",  kParamGateAttack,      0.5f, 50.0f,   "ms", 1, false },
        { "Release", kParamGateRelease,    10.0f, 1000.0f, "ms", 0, false },
        { "Range",   kParamGateRange,       0.0f, 80.0f,   "dB", 0, false },
    }, false, nullptr, StompShape::Standard, StompIcon::Gate },
    { "Compressor", kParamCompOn,     kParamCompBypass,     kParamCompPosition,  1, Color(175, 120, 225), {
        { "Thresh",  kParamCompThreshold, -60.0f, 0.0f,    "dB", 1, false },
        { "Ratio",   kParamCompRatio,       1.0f, 20.0f,   ":1", 1, false },
        { "Attack",  kParamCompAttack,      0.5f, 100.0f,  "ms", 1, false },
        { "Release", kParamCompRelease,    10.0f, 1000.0f, "ms", 0, false },
        { "Makeup",  kParamCompMakeup,      0.0f, 24.0f,   "dB", 1, false },
    }, false, nullptr, StompShape::Standard, StompIcon::Compressor },
    { "Wah",        kParamWahOn,      kParamWahBypass,      kParamWahPosition,   2, Color(235, 155, 60), {
        { "Pedal",   kParamWahPedal,  0.0f, 1.0f,  "", 0, true },
        { "Q",       kParamWahQ,      0.5f, 10.0f, "", 1, false },
    }, false, nullptr, StompShape::Angled, StompIcon::Wah },
    { "Screamer",   kParamScreamerOn, kParamScreamerBypass, kParamScreamerPosition, 3, Color(235, 95, 70), {
        { "Drive",   kParamScreamerDrive,  1.0f, 20.0f,  "x", 1, false },
        { "Tone",    kParamScreamerTone,   0.05f, 1.0f,  "",  0, true },
        { "Level",   kParamScreamerLevel, -24.0f, 12.0f, "dB", 1, false },
    }, false, nullptr, StompShape::Standard, StompIcon::Overdrive },
    { "Amp",        kParamAmpOn,      kParamAmpBypass,      kParamAmpPosition,   5, Color(90, 170, 255), {
        { "Type",    kParamAmpType,     0.0f, float(ampforge::kAmpVoicingCount - 1), "", 0, false, false, true },
        { "Drive",   kParamAmpDrive,    0.0f, 36.0f,  "dB", 1, false },
        { "Bass",    kParamAmpBass,   -12.0f, 12.0f,  "dB", 1, false },
        { "Mid",     kParamAmpMid,    -12.0f, 12.0f,  "dB", 1, false },
        { "Treble",  kParamAmpTreble, -12.0f, 12.0f,  "dB", 1, false },
        { "Presence", kParamAmpPresence, 0.0f, 12.0f, "dB", 1, false },
        { "Volume",  kParamAmpVolume, -24.0f, 12.0f,  "dB", 1, false },
    }, false, nullptr, StompShape::Wide, StompIcon::AmpHead },
    { "Chorus",     kParamChorusOn,   kParamChorusBypass,   kParamChorusPosition, 13, Color(70, 205, 195), {
        { "Rate",    kParamChorusRate,   0.05f, 5.0f,  "Hz", 2, false },
        { "Depth",   kParamChorusDepth,  0.5f, 20.0f,  "ms", 1, false },
        { "Mix",     kParamChorusMix,    0.0f, 1.0f,   "",   0, true },
        { "Sync",    kParamChorusSync,   0.0f, float(kSyncDivisionCount - 1), "", 0, false, true },
    }, false, nullptr, StompShape::Standard, StompIcon::Chorus },
    { "Phaser",     kParamPhaserOn,   kParamPhaserBypass,   kParamPhaserPosition, 14, Color(185, 115, 235), {
        { "Rate",    kParamPhaserRate,  0.05f, 5.0f, "Hz", 2, false },
        { "Depth",   kParamPhaserDepth, 0.0f, 1.0f,  "",   0, true },
        { "Mix",     kParamPhaserMix,   0.0f, 1.0f,  "",   0, true },
    }, false, nullptr, StompShape::HexCut, StompIcon::Phaser },
    { "Tremolo",    kParamTremoloOn,  kParamTremoloBypass,  kParamTremoloPosition, 15, Color(235, 205, 60), {
        { "Rate",    kParamTremoloRate,  0.5f, 15.0f, "Hz", 1, false },
        { "Depth",   kParamTremoloDepth, 0.0f, 1.0f,  "",   0, true },
        { "Sync",    kParamTremoloSync,  0.0f, float(kSyncDivisionCount - 1), "", 0, false, true },
    }, false, nullptr, StompShape::Standard, StompIcon::Tremolo },
    { "Delay",      kParamDelayOn,    kParamDelayBypass,    kParamDelayPosition,  16, Color(95, 225, 145), {
        { "Time",     kParamDelayTime,      10.0f, 1500.0f, "ms", 0, false },
        { "Feedback", kParamDelayFeedback,   0.0f, 0.95f,   "",   0, true },
        { "Mix",      kParamDelayMix,        0.0f, 1.0f,    "",   0, true },
        { "Sync",     kParamDelaySync,       0.0f, float(kSyncDivisionCount - 1), "", 0, false, true },
    }, false, nullptr, StompShape::Standard, StompIcon::Delay },
    { "Reverb",     kParamReverbOn,   kParamReverbBypass,   kParamReverbPosition, 17, Color(115, 125, 235), {
        { "Room",     kParamReverbRoomSize, 0.0f, 1.0f, "", 0, true },
        { "Damping",  kParamReverbDamping,  0.0f, 1.0f, "", 0, true },
        { "Mix",      kParamReverbMix,      0.0f, 1.0f, "", 0, true },
    }, false, nullptr, StompShape::Wide, StompIcon::Reverb },
    // Both appended at the end of the table (rather than where they
    // belong tonally) so every pedal above keeps the same array index.
    // Their defaultPosition fields are what actually place them correctly
    // when added.
    { "Distortion", kParamDistortionOn, kParamDistortionBypass, kParamDistortionPosition, 4, Color(220, 75, 120), {
        { "Drive",   kParamDistortionDrive,  1.0f, 30.0f,  "x", 1, false },
        { "Tone",    kParamDistortionTone,   0.05f, 1.0f,  "",  0, true },
        { "Level",   kParamDistortionLevel, -24.0f, 12.0f, "dB", 1, false },
    }, false, nullptr, StompShape::Mini, StompIcon::Distortion },
    { "Cabinet",    kParamCabinetOn, kParamCabinetBypass, kParamCabinetPosition, 6, Color(200, 160, 90), {
        { "Mix",     kParamCabinetMix,    0.0f, 1.0f,   "",   0, true },
        { "Level",   kParamCabinetLevel, -24.0f, 12.0f, "dB", 1, false },
    }, true, kCabinetIRStateKey, StompShape::Wide, StompIcon::Cabinet, "Load IR File..." },
    { "NAM",        kParamNamOn,     kParamNamBypass,     kParamNamPosition, 7, Color(230, 120, 200), {
        { "In",      kParamNamInputTrim,    -24.0f, 24.0f, "dB", 1, false },
        { "Mix",     kParamNamMix,             0.0f, 1.0f,  "",   0, true },
        { "Out",     kParamNamOutputLevel,  -24.0f, 12.0f, "dB", 1, false },
    }, true, kNamModelStateKey, StompShape::HexCut, StompIcon::Neural, "Load NAM Model..." },
    // Appended at the end like Distortion/Cabinet/NAM above, same
    // reasoning (existing entries' indices stay stable). The only pedal
    // here with isVocal = true - see kPaletteRows below for what that
    // drives in the palette.
    { "Autotune",   kParamAutotuneOn, kParamAutotuneBypass, kParamAutotunePosition, 8, Color(255, 130, 175), {
        { "Key",     kParamAutotuneKey,   0.0f, 11.0f, "", 0, false, false, false, false, true },
        { "Scale",   kParamAutotuneScale, 0.0f, float(ampforge::kScaleCount - 1), "", 0, false, false, false, true },
        { "Speed",   kParamAutotuneSpeed, 0.0f, 1.0f,  "", 0, true },
    }, false, nullptr, StompShape::Standard, StompIcon::Autotune, "Load File...", true },
    { "De-esser",   kParamDeEsserOn, kParamDeEsserBypass, kParamDeEsserPosition, 9, Color(120, 200, 220), {
        { "Freq",      kParamDeEsserFrequency, 1000.0f, 16000.0f, "Hz", 0, false },
        { "Thresh",    kParamDeEsserThreshold,   -60.0f,    0.0f, "dB", 1, false },
        { "Reduction", kParamDeEsserReduction,     0.0f,   24.0f, "dB", 1, false },
    }, false, nullptr, StompShape::Mini, StompIcon::DeEsser, "Load File...", true },
    // A general-purpose 3-band parametric EQ pedal (core/EqBlock.hpp) -
    // unlike Amp's own Bass/Mid/Treble tone stack, every band's center
    // frequency is adjustable here too, not fixed per Amp Type voicing.
    // Appended at the end like Autotune/De-esser above, same reasoning
    // (existing entries' indices stay stable). No KnobDef list - each
    // band is a single draggable point on the EQ curve graph instead (see
    // hasEqCurve/kEqBands/drawEqCurve()), not six separate knobs.
    { "EQ",         kParamEqOn, kParamEqBypass, kParamEqPosition, 18, Color(170, 210, 90), {
    }, false, nullptr, StompShape::Wide, StompIcon::Eq, "Load File...", false, true },
    // Doubler/Harmonizer/Exciter - three more vocal-oriented blocks,
    // appended at the end like Autotune/De-esser/EQ above, same reasoning
    // (existing entries' indices stay stable).
    { "Doubler",     kParamDoublerOn, kParamDoublerBypass, kParamDoublerPosition, 10, Color(160, 170, 235), {
        { "Delay", kParamDoublerDelay,  5.0f, 50.0f, "ms", 0, false },
        { "Depth", kParamDoublerDepth,  0.0f, 15.0f, "ms", 0, false },
        { "Mix",   kParamDoublerMix,    0.0f, 1.0f,  "",   0, true },
    }, false, nullptr, StompShape::Standard, StompIcon::Doubler, "Load File...", true },
    { "Harmonizer",  kParamHarmonizerOn, kParamHarmonizerBypass, kParamHarmonizerPosition, 11, Color(235, 170, 100), {
        { "Interval", kParamHarmonizerInterval, -12.0f, 12.0f, "st", 0, false },
        { "Mix",      kParamHarmonizerMix,        0.0f,  1.0f, "",   0, true },
    }, false, nullptr, StompShape::HexCut, StompIcon::Harmonizer, "Load File...", true },
    { "Exciter",     kParamExciterOn, kParamExciterBypass, kParamExciterPosition, 12, Color(255, 225, 120), {
        { "Freq",   kParamExciterFrequency, 1500.0f, 14000.0f, "Hz", 0, false },
        { "Amount", kParamExciterAmount,       0.0f,     1.0f, "",   0, true },
    }, false, nullptr, StompShape::Mini, StompIcon::Exciter, "Load File...", true },
};
// clang-format on
static constexpr int kPedalDefCount = sizeof(kPedalDefs) / sizeof(kPedalDefs[0]);

// The EQ pedal's three bands, for the curve graph (see drawEqCurve()) -
// mirrors core/EqBlock.hpp's own fixed filter type/Q per band exactly, so
// the curve drawn here is computed from the *same* coefficient formulas
// the DSP actually runs (core/Biquad.hpp's magnitudeDB()), not just a
// visual approximation. freqMin/freqMax match kParamEq*Freq's own
// declared ranges in ChainPlugin.cpp's initParameter().
struct EqBandDef
{
    int freqParam, gainParam;
    float freqMin, freqMax;
    ampforge::Biquad::Type type;
    float q;
};
static constexpr float kEqGainRangeDB = 15.0f; // matches kParamEq*Gain's -15..15 range
static constexpr float kEqGraphMinHz = 20.0f;
static constexpr float kEqGraphMaxHz = 20000.0f;
static const EqBandDef kEqBands[3] =
{
    { kParamEqLowFreq,  kParamEqLowGain,    40.0f,   500.0f, ampforge::Biquad::Type::LowShelf,  0.707f },
    { kParamEqMidFreq,  kParamEqMidGain,   200.0f,  5000.0f, ampforge::Biquad::Type::Peak,       1.0f   },
    { kParamEqHighFreq, kParamEqHighGain, 1000.0f, 12000.0f, ampforge::Biquad::Type::HighShelf,  0.707f },
};

// Shared with formatKnobValue()'s isAutotuneKey handling and
// frequencyToNote() (the Tuner overlay) - both need the same 12 semitone
// names, so this lives here once instead of as two separate copies.
static const char* const kNoteNames[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };

// The Input panel's Gain knob isn't part of kPedalDefs (it's a fixed
// pre-chain trim, not a reorderable/toggleable pedal - see
// ChainParameters.hpp's comment on kParamInputGain), but it still needs
// to plug into the same drag/type-to-edit knob code every pedal's knobs
// use. kInputPedalIndex is a sentinel "pedal index" one past the last
// real one - resolveKnob() below is what the shared code calls through
// instead of indexing into kPedalDefs directly, so it can hand back this
// one knob without kPedalDefs needing a matching entry.
static constexpr int kInputPedalIndex = kPedalDefCount;
static const KnobDef kInputGainKnob = { "Gain", kParamInputGain, -24.0f, 24.0f, "dB", 1, false };

// One row in the palette - either a pedal (pedalIndex >= 0) or a section
// header (isHeader, pedalIndex == -1) splitting GUITAR from VOCAL pedals.
// y/height are computed once, right here, rather than derived from a
// `row * kPaletteItemH` formula at each of the palette's render/hit-test
// call sites - this file already has an explicit, commented lesson
// (rackModuleWidth()'s comment) about that exact kind of duplicated
// layout formula causing a real bug, so this follows the fix it already
// adopted instead of repeating the mistake. Header rows are shorter than
// pedal rows, which is exactly the case a single shared formula can't
// express anyway.
struct PaletteRow
{
    bool isHeader;
    const char* headerLabel;
    int pedalIndex; // -1 for a header row
    float y;
    float height;
};

static constexpr float kPaletteHeaderH = 24.0f;

// Guitar pedals first (in recommended signal-chain order, matching where
// they actually land in the rack via defaultPosition - not kPedalDefs's
// own array order, since new pedal types get appended at the end of that
// array to keep existing indices stable, see PedalDef's comment above),
// then a "VOCAL" header and the vocal-only pedals (currently just
// Autotune - see PedalDef::isVocal) the same way.
static const std::vector<PaletteRow> kPaletteRows = []()
{
    std::vector<int> guitarIdx, vocalIdx;
    for (int i = 0; i < kPedalDefCount; ++i)
        (kPedalDefs[i].isVocal ? vocalIdx : guitarIdx).push_back(i);

    const auto byDefaultPosition = [](int a, int b)
    {
        return kPedalDefs[a].defaultPosition < kPedalDefs[b].defaultPosition;
    };
    std::sort(guitarIdx.begin(), guitarIdx.end(), byDefaultPosition);
    std::sort(vocalIdx.begin(), vocalIdx.end(), byDefaultPosition);

    std::vector<PaletteRow> rows;
    float y = kRackTop;
    for (int i : guitarIdx)
    {
        rows.push_back({ false, nullptr, i, y, kPaletteItemH });
        y += kPaletteItemH;
    }
    if (!vocalIdx.empty())
    {
        rows.push_back({ true, "VOCAL", -1, y, kPaletteHeaderH });
        y += kPaletteHeaderH;
        for (int i : vocalIdx)
        {
            rows.push_back({ false, nullptr, i, y, kPaletteItemH });
            y += kPaletteItemH;
        }
    }
    return rows;
}();

// A blank starting point for "+ New Preset" - only Amp present, flat
// and neutral, everything else off the board.
// clang-format off
static const float kBlankPresetValues[kParamCount] =
{
    /* Gate      on,pos,thr,atk,rel */          0.0f, 0.0f, -50.0f, 5.0f, 150.0f,
    /* Comp      on,pos,thr,ratio,atk,rel,mkup */ 0.0f, 1.0f, -18.0f, 4.0f, 10.0f, 100.0f, 0.0f,
    /* Wah       on,pos,pedal,q */               0.0f, 2.0f, 0.5f, 3.0f,
    /* Screamer  on,pos,drive,tone,level */      0.0f, 3.0f, 1.0f, 0.5f, 0.0f,
    /* Amp       pos,drive,bass,mid,treble,vol */ 5.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
    /* Chorus    on,pos,rate,depth,mix */        0.0f, 13.0f, 1.0f, 5.0f, 0.5f,
    /* Phaser    on,pos,rate,depth,mix */        0.0f, 14.0f, 0.5f, 0.7f, 0.5f,
    /* Tremolo   on,pos,rate,depth */            0.0f, 15.0f, 5.0f, 0.5f,
    /* Delay     on,pos,time,fb,mix */           0.0f, 16.0f, 300.0f, 0.3f, 0.3f,
    /* Reverb    on,pos,room,damp,mix */         0.0f, 17.0f, 0.5f, 0.5f, 0.3f,
    /* Bypass x9 */                              0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
    /* Distortion on,pos,drive,tone,level,bypass */ 0.0f, 4.0f, 4.0f, 0.5f, 0.0f, 0.0f,
    /* Cabinet    on,pos,mix,level,bypass */        0.0f, 6.0f, 1.0f, 0.0f, 0.0f,
    /* Gate Range */                                40.0f,
    /* Input Gain */                                0.0f,
    /* Delay/Tremolo/Chorus sync, Tuner on, Amp Type - zero defaults */
    0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
    /* NAM on,pos,inputTrim,outputLevel,mix,bypass */ 0.0f, 7.0f, 0.0f, 0.0f, 1.0f, 0.0f,
    /* Amp on,bypass */                                1.0f, 0.0f,
    /* Autotune on,pos,key,scale,speed,bypass */       0.0f, 8.0f, 0.0f, 0.0f, 0.5f, 0.0f,
    /* De-esser on,pos,freq,threshold,reduction,bypass */ 0.0f, 9.0f, 6000.0f, -30.0f, 12.0f, 0.0f,
    /* EQ on,pos,lowFreq,lowGain,midFreq,midGain,highFreq,highGain,bypass */
    0.0f, 18.0f, 100.0f, 0.0f, 800.0f, 0.0f, 3000.0f, 0.0f, 0.0f,
    /* Amp Presence */ 0.0f,
    /* Doubler on,pos,delay,depth,mix,bypass */ 0.0f, 10.0f, 20.0f, 4.0f, 0.4f, 0.0f,
    /* Harmonizer on,pos,interval,mix,bypass */ 0.0f, 11.0f, 7.0f, 0.4f, 0.0f,
    /* Exciter on,pos,freq,amount,bypass */ 0.0f, 12.0f, 6000.0f, 0.3f, 0.0f,
};
// clang-format on

// Presets in memory use the same entry type as the on-disk format. The
// format itself (versioned header, append-only values, CRLF handling,
// newer-version handling) lives in PresetFile.hpp so the unit tests can
// exercise it without DPF; docs/COMPATIBILITY.md explains the rules.
using CustomPreset = AmpForgePresetFile::Entry<kParamCount>;

class ChainUI : public UI
{
    // The layout's design size, in the logical units every coordinate in
    // this file uses - see viewScale().
    static constexpr uint kDesignWidth = 1100;
    static constexpr uint kDesignHeight = 720;

public:
    ChainUI()
        // Widened from the original 1000 - the Amp card now has 7 knobs
        // (Type/Drive/Bass/Mid/Treble/Presence/Volume), and at 1000 its
        // last knob's value chip would spill past rackModuleWidth()'s
        // right edge, past what onMouse()'s hit-test rect even covers.
        : UI(kDesignWidth, kDesignHeight)
    {
        loadSharedResources();
        std::fill(std::begin(paramValues), std::end(paramValues), 0.0f);
        std::fill(std::begin(displayValues), std::end(displayValues), 0.0f);
        std::fill(std::begin(moduleAlpha), std::end(moduleAlpha), 1.0f);
        std::fill(std::begin(moduleRemoving), std::end(moduleRemoving), false);
        std::fill(std::begin(moduleAnimOffset), std::end(moduleAnimOffset), 0.0f);
        lastFrameTime = std::chrono::steady_clock::now();
        loadCustomPresets();
        loadFactoryOverrides();
        loadHiddenFactoryPresets();
        standaloneAudioAvailable = (ampforgeStandaloneAudioAvailable != nullptr) &&
                                   ampforgeStandaloneAudioAvailable();
        // Plugin builds never reach out to the network - only the standalone
        // executable (whose strong ampforgeStandaloneApp() overrides the
        // plugin fallback) checks for updates, and it does so once at start.
        standaloneApp = (ampforgeStandaloneApp != nullptr) && ampforgeStandaloneApp();
        if (standaloneApp)
        {
            updateChecker.check(AmpForgeUpdate::Checker::currentVersion());
            updateInfo = updateChecker.info();
            updateSeenRevision = updateInfo.revision;
        }
    }

protected:
    // DPF sizes the window, and reports mouse positions, in physical pixels:
    // on a Retina/HiDPI display the 1100x720 we ask for becomes 2200x1440.
    // Drawing in raw pixels there left the whole UI at half size in a corner
    // of its own window. Everything is laid out in logical units instead and
    // scaled to fit the window. Deriving the factor from the window's actual
    // size, not getScaleFactor(), also keeps it right when the window moves
    // to a display with another density (DPF never updates that value), and
    // makes enlarging the window enlarge the UI.
    float viewScale() const
    {
        const float fit = std::min(static_cast<float>(getWidth()) / static_cast<float>(kDesignWidth),
                                   static_cast<float>(getHeight()) / static_cast<float>(kDesignHeight));
        return std::max(0.5f, fit);
    }

    float viewWidth() const { return static_cast<float>(getWidth()) / viewScale(); }
    float viewHeight() const { return static_cast<float>(getHeight()) / viewScale(); }

    // Keep both scroll offsets within the visible range so resizing/zooming
    // the window or removing a pedal never leaves empty space stranded below
    // the content.
    void clampScrollOffsets(float height)
    {
        const float paletteMax = std::max(0.0f, paletteContentHeight() - (height - kRackTop - kPaletteFooterH));
        paletteScrollOffset = std::max(-paletteMax, std::min(0.0f, paletteScrollOffset));

        const float rackMax = std::max(0.0f, totalContentHeight() - (height - kPedalRackTop));
        scrollOffset = std::max(-rackMax, std::min(0.0f, scrollOffset));
    }

    void parameterChanged(uint32_t index, float value) override
    {
        if (index < kParamCount)
            paramValues[index] = value;
        repaint();
    }

    // A host's own program/preset browser (VST3, CLAP and LV2 hosts can all
    // expose one, alongside our own in-UI dropdown) can switch presets too,
    // via ChainPlugin::loadProgram() - each parameter arrives back here
    // through the parameterChanged() override above, but nothing keeps the
    // preset name label or the A/B slots in sync for that path unless we do
    // it here, the same way handleDropdownClick() does for our own
    // dropdown (see resetABCompare()'s comment for why that matters).
    void programLoaded(uint32_t index) override
    {
        if (index < kProgramCount)
        {
            resetABCompare();
            activePresetName = kPresets[index].name;
        }
        repaint();
    }

    void uiIdle() override
    {
        const auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - lastFrameTime).count();
        lastFrameTime = now;
        dt = std::max(0.0f, std::min(dt, 0.05f)); // clamp so a stall doesn't cause a jump

        bool anyChanged = false;

        if (pickedFolder.valid() && pickedFolder.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            const std::string folder = pickedFolder.get();
            if (!folder.empty())
            {
                AmpForgeTone3000::Client::addLibraryFolder(folder);
                refreshTone3000Library();
                libraryFolder = folder;
                libraryFolderListOpen = false;
                librarySubfolders = true;
                tone3000Selected = -1;
                tone3000LibraryScroll = 0.0f;
                repaint();
            }
        }

        // Without a JACK server (always on macOS and Windows, and on Linux
        // when neither jackd nor pipewire-jack is running) DPF's standalone
        // falls back to a native RtAudio stream that it opens output-only:
        // capture stays off until the app explicitly asks for it. AmpForge
        // is useless without its input, so ask on the first idle tick (the
        // output stream is fully up by then). With a real JACK server this
        // is a no-op - supportsAudioInput() is false there because JACK's
        // own input ports are used instead of the native capture path.
        //
        // A failed request is retried a few times, a couple of seconds
        // apart: on macOS the first attempt can fail while the microphone
        // permission prompt is still waiting, and a USB interface may still
        // be initialising. The retries are bounded so a machine with no
        // input device at all doesn't keep reopening the output stream.
        if (standaloneApp)
        {
            if (!audioInputRequested)
            {
                audioInputRequested = true;
                audioInputAttemptsLeft = kAudioInputAttempts;
            }
            if (audioInputAttemptsLeft > 0 && now >= nextAudioInputAttempt &&
                DISTRHO_NAMESPACE::supportsAudioInput() &&
                !DISTRHO_NAMESPACE::isAudioInputEnabled())
            {
                if (DISTRHO_NAMESPACE::requestAudioInput())
                {
                    audioInputAttemptsLeft = 0;
                }
                else
                {
                    --audioInputAttemptsLeft;
                    nextAudioInputAttempt = now + std::chrono::milliseconds(
                        static_cast<int>(kAudioInputRetryDelaySec * 1000.0f));
                    d_stderr2("AmpForge: could not open the audio input device");
                }
            }
        }

        // Blink the preset-name caret independently of mouse/key traffic -
        // uiIdle() is the only thing guaranteed to run while the dialog sits
        // there untouched.
        if (savingPreset)
        {
            presetNameCaretTimer += dt;
            if (presetNameCaretTimer >= 0.5f)
            {
                presetNameCaretTimer = 0.0f;
                presetNameCaretOn = !presetNameCaretOn;
                anyChanged = true;
            }
        }

        // Keep the standalone audio panel's device list live - hardware can
        // be plugged in or renamed while the panel is open.
        if (audioSettingsOpen && now >= audioSettingsNextRefresh)
        {
            refreshAudioSettings();
            anyChanged = true;
        }

        // The update check and any auto-install run on worker threads, so
        // uiIdle() polls their shared state instead of being woken by them.
        // A revision bump is the only signal the UI needs; both are cheap
        // mutex-protected struct copies.
        if (standaloneApp)
        {
            const AmpForgeUpdate::UpdateInfo latestInfo = updateChecker.info();
            if (latestInfo.revision != updateSeenRevision)
            {
                updateSeenRevision = latestInfo.revision;
                updateInfo = latestInfo;
                anyChanged = true;
            }

            const AmpForgeUpdate::InstallResult latestInstall = updateChecker.lastInstall();
            if (latestInstall.revision != updateInstallSeenRevision)
            {
                updateInstallSeenRevision = latestInstall.revision;
                updateInstall = latestInstall;
                anyChanged = true;
            }
        }

        // TONE3000 flow: same revision-polling pattern as the update checker
        // above. Polled unconditionally rather than only while the dialog is
        // open or the worker's `running` flag is set: the worker publishes its
        // final phase and clears `running` back to back, so a frame that lands
        // just after that would miss the Done snapshot and a download the user
        // closed the dialog on would never reach its slot. A snapshot is a
        // mutex-protected struct copy, cheap enough to read every frame.
        {
            const AmpForgeTone3000::Snapshot latest = tone3000Client.snapshot();
            if (latest.revision != tone3000SeenRevision)
            {
                tone3000SeenRevision = latest.revision;
                tone3000State = latest;
                anyChanged = true;

                // Done means the file is on disk and validated. Hand it to
                // the slot exactly once per saved path, through the same
                // setState() the file picker uses, so the DSP side validates
                // and loads it exactly as it would a manually chosen file
                // (including keeping the previous model if the new one fails
                // to parse - see ChainPlugin's kNamModelStateKey handling).
                if (tone3000State.phase == AmpForgeTone3000::Phase::Done &&
                    !tone3000State.savedPath.empty() &&
                    tone3000State.savedPath != tone3000AppliedPath)
                {
                    tone3000AppliedPath = tone3000State.savedPath;
                    const char* stateKey = (tone3000State.kind == AmpForgeTone3000::AssetKind::Nam)
                                               ? kNamModelStateKey
                                               : kCabinetIRStateKey;
                    setState(stateKey, tone3000State.savedPath.c_str());

                    // The standalone's JACK backend forwards a UI-initiated
                    // setState() straight to the plugin without echoing it
                    // back to the UI (DistrhoPluginJACK.cpp's setState() is
                    // just fPlugin.setState(key, value)). Without this local
                    // copy the card's file-loader button and the sidebar
                    // would keep showing the old/empty slot even though the
                    // model really did load - the "nothing happened after I
                    // downloaded a NAM" feeling. This mirrors what DPF's own
                    // file picker does in DistrhoUIPrivateData.hpp::
                    // onFileSelected() (setState + stateChanged). VST3/CLAP
                    // deliver the same key back later; stateChanged's
                    // `changed` guard makes the second delivery a no-op.
                    stateChanged(stateKey, tone3000State.savedPath.c_str());

                    if (tone3000Tab == 1)
                    {
                        refreshTone3000Library();
                        tone3000Selected = -1;
                        // A filter left over from before the download could
                        // hide the file that just landed; show everything.
                        tone3000LibraryFilter = 0;
                        libraryFolder.clear();
                        for (std::size_t i = 0; i < tone3000Library.size(); ++i)
                        {
                            if (comparablePath(tone3000Library[i].path) ==
                                comparablePath(tone3000State.savedPath))
                                tone3000Selected = static_cast<int>(i);
                        }
                    }
                }
            }
            else if (tone3000State.phase == AmpForgeTone3000::Phase::Downloading)
            {
                // Byte counts do not bump the revision (that would be dozens
                // of snapshots a second); the watcher's counter is read here
                // instead. The bar itself is time-based, so it always wants a
                // new frame.
                tone3000State.downloadedBytes = latest.downloadedBytes;
                anyChanged = true;
            }

            // Spinners and the download bar are driven by wall-clock time,
            // so keep frames coming while one of them is on screen.
            const auto tonePhase = tone3000State.phase;
            if (tone3000Open &&
                (tonePhase == AmpForgeTone3000::Phase::Starting ||
                 tonePhase == AmpForgeTone3000::Phase::LoadingTone ||
                 tonePhase == AmpForgeTone3000::Phase::WaitingForBrowser ||
                 tonePhase == AmpForgeTone3000::Phase::Downloading))
                anyChanged = true;
        }

        // The Library tab reflects the folder, so re-scan it on a slow timer
        // - files can appear there from a download that finished while the
        // tab was closed, or because the user dropped a .nam in by hand.
        if (tone3000Open && tone3000Tab == 1 && now >= tone3000NextLibraryScan)
        {
            refreshTone3000Library();
            tone3000NextLibraryScan = now + std::chrono::milliseconds(
                static_cast<int>(kTone3000LibraryRefreshSec * 1000.0f));
            anyChanged = true;
        }

        // Frame-rate independent easing: however often the host calls
        // uiIdle(), the animation converges at the same real-world speed.
        const float valueStep = 1.0f - std::exp(-dt * kValueAnimSpeed);
        for (uint32_t i = 0; i < kParamCount; ++i)
        {
            const float diff = paramValues[i] - displayValues[i];
            if (std::fabs(diff) > kAnimSnapEpsilon)
            {
                displayValues[i] += diff * valueStep;
                anyChanged = true;
            }
            else if (displayValues[i] != paramValues[i])
            {
                displayValues[i] = paramValues[i];
                anyChanged = true;
            }
        }

        const float moduleStep = 1.0f - std::exp(-dt * kModuleAnimSpeed);
        for (int i = 0; i < kPedalDefCount; ++i)
        {
            const float target = moduleRemoving[i] ? 0.0f : 1.0f;
            const float diff = target - moduleAlpha[i];
            if (std::fabs(diff) > kAnimSnapEpsilon)
            {
                moduleAlpha[i] += diff * moduleStep;
                anyChanged = true;
            }
            else if (moduleAlpha[i] != target)
            {
                moduleAlpha[i] = target;
                anyChanged = true;
            }

            if (moduleRemoving[i] && moduleAlpha[i] <= 0.02f)
            {
                // Fade-out finished - actually take the pedal off the board now.
                moduleRemoving[i] = false;
                moduleAlpha[i] = 1.0f;
                const int onParam = kPedalDefs[i].onParam;
                if (onParam >= 0)
                {
                    // Snapshot where every card is drawn before this card
                    // leaves the chain, so the cards below can glide up to
                    // close the gap instead of snapping a full slot.
                    float oldY[kPedalDefCount];
                    snapshotModuleVisualY(oldY);
                    editParameter(onParam, true);
                    setParameterValue(onParam, 0.0f);
                    paramValues[onParam] = 0.0f;
                    editParameter(onParam, false);
                    moduleAnimOffset[i] = 0.0f;
                    shiftModuleOffsetsAfterReflow(oldY, -1);
                    if (settlingModuleIndex == i)
                        settlingModuleIndex = -1;
                }
                anyChanged = true;
            }
        }

        // Cards shifted to a new slot (a drag reorder, or an add/remove in
        // the middle) glide there instead of teleporting: moduleAnimOffset
        // is the leftover distance from their previous drawn position and
        // decays to zero here. See shiftModuleOffsetsAfterReflow().
        const float slideStep = 1.0f - std::exp(-dt * kModuleSlideSpeed);
        for (int i = 0; i < kPedalDefCount; ++i)
        {
            float& offset = moduleAnimOffset[i];
            if (std::fabs(offset) > 0.05f)
            {
                offset -= offset * slideStep;
                if (std::fabs(offset) <= 0.05f)
                    offset = 0.0f;
                anyChanged = true;
            }
            else if (offset != 0.0f)
            {
                offset = 0.0f;
                anyChanged = true;
            }
        }
        // The settled card no longer needs its "picked up" shadow once the
        // glide into its slot has finished.
        if (settlingModuleIndex >= 0 && moduleAnimOffset[settlingModuleIndex] == 0.0f)
            settlingModuleIndex = -1;

        if (saveToastAlpha > 0.0f)
        {
            saveToastAlpha = std::max(0.0f, saveToastAlpha - dt / 1.4f);
            anyChanged = true;
        }

        const float dropdownTarget = presetDropdownOpen ? 1.0f : 0.0f;
        const float dropdownDiff = dropdownTarget - dropdownAnim;
        if (std::fabs(dropdownDiff) > kAnimSnapEpsilon)
        {
            dropdownAnim += dropdownDiff * (1.0f - std::exp(-dt * kDropdownAnimSpeed));
            anyChanged = true;
        }
        else if (dropdownAnim != dropdownTarget)
        {
            dropdownAnim = dropdownTarget;
            anyChanged = true;
        }

        if (anyChanged)
            repaint();
    }

    void onNanoDisplay() override
    {
        const float s      = viewScale();
        const float width  = static_cast<float>(getWidth()) / s;
        const float height = static_cast<float>(getHeight()) / s;
        clampScrollOffsets(height);

        save();
        scale(s, s);

        beginPath();
        rect(0.0f, 0.0f, width, height);
        fillPaint(linearGradient(0.0f, 0.0f, 0.0f, height, Color(23, 23, 28), Color(13, 13, 16)));
        fill();
        closePath();

        drawTopBar(width);
        drawControlBar();
        drawPalette(height);
        drawRack(width, height);
        drawInputPanel(width);
        drawStatusSidebar(width);
        drawPaletteDragGhost();
        drawPresetDropdown();
        drawSaveModal(width, height);
        drawAudioSettingsModal(width, height);
        drawUpdateModal(width, height);
        drawTone3000Modal(width, height);
        drawTunerOverlay(width, height);
        restore();
    }

    bool onCharacterInput(const CharacterInputEvent& ev) override
    {
        if (savingPreset)
        {
            // Control characters (Backspace, Delete, Enter, Escape, Tab...)
            // can arrive here too on some platforms alongside their own
            // onKeyboard event - appending them as literal bytes fought with
            // onKeyboard's Backspace handling (it looked like Backspace did
            // nothing, since the control byte it had just added got popped
            // right back off). Only printable text belongs in the name.
            //
            // Some hosts only fill `string`, some only fill `character`
            // (DPF's VST2/VST3 path leaves `string` empty while pugl, used
            // by the standalone app, fills both), so accept whichever is
            // present. Falling back to encoding the code point is what makes
            // typing work in DAW hosts - appending an empty `string` was the
            // old behavior and made the field look completely dead in VST3.
            if (ev.string[0] != '\0' || (ev.character >= 0x20 && ev.character != 0x7f))
            {
                std::string text = (ev.string[0] != '\0') ? std::string(ev.string)
                                                          : utf8FromCodepoint(ev.character);

                // A few hosts pack control bytes into `string` too; strip
                // only ASCII controls (UTF-8's multi-byte lead/continuation
                // bytes are all >= 0x80, so this can't split a character).
                text.erase(std::remove_if(text.begin(), text.end(),
                                          [](unsigned char c) { return c < 0x20 || c == 0x7f; }),
                           text.end());

                if (!text.empty())
                {
                    if (presetNameSelectAll)
                    {
                        nameInputBuffer.clear();
                        presetNameCaret = 0;
                        presetNameSelectAll = false;
                    }

                    const std::size_t remaining = nameInputBuffer.size() < 40
                                                ? 40 - nameInputBuffer.size() : 0;
                    if (remaining > 0)
                    {
                        if (text.size() > remaining)
                            text.resize(utf8PrefixLength(text, remaining));
                        if (!text.empty())
                        {
                            if (presetNameCaret > nameInputBuffer.size())
                                presetNameCaret = nameInputBuffer.size();
                            nameInputBuffer.insert(presetNameCaret, text);
                            presetNameCaret += text.size();
                        }
                    }

                    presetNameCaretOn = true;
                    presetNameCaretTimer = 0.0f;
                }
            }
            repaint();
            return true;
        }

        if (editingKnobPedal >= 0)
        {
            // Some hosts deliver Enter/Backspace/Escape only as text
            // events, never as key events - handle them here as well as in
            // onKeyboard() below, so confirming a typed value works
            // regardless of which of the two the host actually sends
            // (issue #4: "there was a text box, but confirming doesn't
            // work"). If both arrive, the key event runs first and closes
            // the editor, so the text event simply falls through.
            if (ev.character == '\r' || ev.character == '\n')
            {
                confirmKnobEdit();
                return true;
            }
            if (ev.character == '\b' || ev.character == 0x7f)
            {
                // Backspace edits the pre-filled value instead of being
                // swallowed, so the field stops being "fresh".
                knobEditFresh = false;
                if (!knobEditBuffer.empty())
                    knobEditBuffer.pop_back();
                repaint();
                return true;
            }
            if (ev.character == 0x1b)
            {
                cancelKnobEdit();
                return true;
            }

            const char c = ev.string[0];
            const bool isDigit = (c >= '0' && c <= '9');
            // While the field is fresh it is conceptually "selected", so the
            // checks look at what the buffer will hold after the replacement.
            const bool isDot = (c == '.') && (knobEditFresh || knobEditBuffer.find('.') == std::string::npos);
            const bool isMinus = (c == '-') && (knobEditFresh || knobEditBuffer.empty());
            if ((isDigit || isDot || isMinus) && (knobEditFresh || knobEditBuffer.size() < 12))
            {
                // First keystroke replaces the value the editor opened
                // with, so typing "2.5" over a shown "1.0" yields 2.5.
                if (knobEditFresh)
                {
                    knobEditBuffer.clear();
                    knobEditFresh = false;
                }
                knobEditBuffer += c;
            }
            repaint();
            return true;
        }

        return false;
    }

    bool onKeyboard(const KeyboardEvent& ev) override
    {
        if (paramValues[kParamTunerOn] > 0.5f)
        {
            if (ev.press && ev.key == kKeyEscape)
                closeTuner();
            return true;
        }

        if (updateDialogOpen)
        {
            if (ev.press && ev.key == kKeyEscape)
            {
                updateDialogOpen = false;
                repaint();
            }
            return true;
        }

        if (audioSettingsOpen)
        {
            if (ev.press && ev.key == kKeyEscape)
            {
                audioSettingsOpen = false;
                repaint();
            }
            return true;
        }

        if (savingPreset)
        {
            if (!ev.press)
                return true;

            if (ev.key == kKeyBackspace)
            {
                if (presetNameSelectAll)
                {
                    nameInputBuffer.clear();
                    presetNameCaret = 0;
                    presetNameSelectAll = false;
                }
                else if (presetNameCaret > 0)
                {
                    const std::size_t from = previousUtf8Boundary(nameInputBuffer, presetNameCaret);
                    nameInputBuffer.erase(from, presetNameCaret - from);
                    presetNameCaret = from;
                }
                presetNameCaretOn = true;
                presetNameCaretTimer = 0.0f;
                repaint();
            }
            else if (ev.key == kKeyDelete)
            {
                if (presetNameSelectAll)
                {
                    nameInputBuffer.clear();
                    presetNameCaret = 0;
                    presetNameSelectAll = false;
                }
                else if (presetNameCaret < nameInputBuffer.size())
                {
                    const std::size_t to = nextUtf8Boundary(nameInputBuffer, presetNameCaret);
                    nameInputBuffer.erase(presetNameCaret, to - presetNameCaret);
                }
                presetNameCaretOn = true;
                presetNameCaretTimer = 0.0f;
                repaint();
            }
            else if (ev.key == kKeyLeft)
            {
                if (presetNameSelectAll)
                {
                    presetNameSelectAll = false;
                    presetNameCaret = 0;
                }
                else
                {
                    presetNameCaret = previousUtf8Boundary(nameInputBuffer, presetNameCaret);
                }
                presetNameCaretOn = true;
                presetNameCaretTimer = 0.0f;
                repaint();
            }
            else if (ev.key == kKeyRight)
            {
                if (presetNameSelectAll)
                {
                    presetNameSelectAll = false;
                    presetNameCaret = nameInputBuffer.size();
                }
                else
                {
                    presetNameCaret = nextUtf8Boundary(nameInputBuffer, presetNameCaret);
                }
                presetNameCaretOn = true;
                presetNameCaretTimer = 0.0f;
                repaint();
            }
            else if (ev.key == kKeyHome)
            {
                presetNameSelectAll = false;
                presetNameCaret = 0;
                presetNameCaretOn = true;
                presetNameCaretTimer = 0.0f;
                repaint();
            }
            else if (ev.key == kKeyEnd)
            {
                presetNameSelectAll = false;
                presetNameCaret = nameInputBuffer.size();
                presetNameCaretOn = true;
                presetNameCaretTimer = 0.0f;
                repaint();
            }
            else if ((ev.mod & kModifierControl) != 0 && (ev.key == 'a' || ev.key == 'A'))
            {
                presetNameSelectAll = !nameInputBuffer.empty();
                presetNameCaret = nameInputBuffer.size();
                presetNameCaretOn = true;
                presetNameCaretTimer = 0.0f;
                repaint();
            }
            else if (ev.key == kKeyEnter)
            {
                confirmSavePreset();
            }
            else if (ev.key == kKeyEscape)
            {
                savingPreset = false;
                nameInputBuffer.clear();
                presetNameSelectAll = false;
                repaint();
            }
            return true;
        }

        if (tone3000Open)
        {
            // The dialog has no text fields, so the only key that means
            // anything is Escape ("close"), and every other key is swallowed
            // rather than falling through to the chain's own shortcuts while
            // a modal is on screen.
            if (ev.press && ev.key == kKeyEscape)
                closeTone3000();
            return true;
        }

        if (editingKnobPedal >= 0)
        {
            if (!ev.press)
                return true;

            if (ev.key == kKeyBackspace)
            {
                knobEditFresh = false;
                if (!knobEditBuffer.empty())
                    knobEditBuffer.pop_back();
                repaint();
            }
            else if (ev.key == kKeyEnter)
            {
                confirmKnobEdit();
            }
            else if (ev.key == kKeyEscape)
            {
                cancelKnobEdit();
            }
            return true;
        }

        return false;
    }

    bool onMouse(const MouseEvent& ev) override
    {
        const float mx = static_cast<float>(ev.pos.getX()) / viewScale();
        const float my = static_cast<float>(ev.pos.getY()) / viewScale();

        // A fresh click anywhere closes an in-progress manual value edit
        // (discarding it) - if the click actually landed on a value chip,
        // the hit-test further below immediately opens a new edit there.
        if (editingKnobPedal >= 0 && ev.press && ev.button == 1)
            cancelKnobEdit();

        // --- Tuner overlay: while open, any click closes it ---
        if (paramValues[kParamTunerOn] > 0.5f)
        {
            if (ev.press && ev.button == 1)
                closeTuner();
            return true;
        }

        // --- Update dialog: while open, it owns all mouse input ---
        if (updateDialogOpen)
        {
            if (ev.press && ev.button == 1)
                handleUpdateClick(mx, my);
            return true;
        }

        // --- Audio settings panel: while open, it owns all mouse input ---
        if (audioSettingsOpen)
        {
            if (ev.press && ev.button == 1)
                handleAudioSettingsClick(mx, my);
            return true;
        }

        // --- Naming modal: while open, it owns all mouse input ---
        if (savingPreset)
        {
            if (ev.press && ev.button == 1)
                handleModalClick(mx, my);
            return true;
        }

        // --- TONE3000 dialog: while open, it owns all mouse input ---
        if (tone3000Open)
        {
            if (ev.press && ev.button == 1)
                handleTone3000Click(mx, my);
            return true;
        }

        // --- Standalone top-bar Updates button ---
        if (standaloneApp && ev.press && ev.button == 1)
        {
            float updateX = 0.0f, updateY = 0.0f;
            getUpdateButtonRect(viewWidth(), updateX, updateY);
            if (mx >= updateX && mx <= updateX + kUpdateButtonW &&
                my >= updateY && my <= updateY + kUpdateButtonH)
            {
                openUpdateDialog();
                return true;
            }
        }

        // --- Standalone top-bar Settings button ---
        if (standaloneAudioAvailable && ev.press && ev.button == 1)
        {
            float settingsX = 0.0f, settingsY = 0.0f;
            getAudioSettingsButtonRect(viewWidth(), settingsX, settingsY,
                                       standaloneApp);
            if (mx >= settingsX && mx <= settingsX + kAudioSettingsButtonW &&
                my >= settingsY && my <= settingsY + kAudioSettingsButtonH)
            {
                openAudioSettings();
                return true;
            }
        }

        if (!ev.press || ev.button != 1)
        {
            if (!ev.press)
            {
                if (draggingScrollbar != 0)
                {
                    draggingScrollbar = 0;
                    repaint();
                }
                if (draggingModuleIndex >= 0)
                {
                    finishModuleDrag();
                    repaint();
                }
                pendingModuleDragIndex = -1;
                if (draggingKnobPedal >= 0)
                {
                    editParameter(resolveKnob(draggingKnobPedal, draggingKnobIndex).paramIndex, false);
                    draggingKnobPedal = -1;
                    draggingKnobIndex = -1;
                    repaint();
                }
                if (eqDraggingBand >= 0)
                {
                    editParameter(kEqBands[eqDraggingBand].freqParam, false);
                    editParameter(kEqBands[eqDraggingBand].gainParam, false);
                    eqDraggingBand = -1;
                    repaint();
                }
                if (paletteDraggingPedal >= 0)
                {
                    finishPaletteDrag(mx, my);
                    repaint();
                }
            }
            return false;
        }

        // --- Dropdown: if open, clicks either land on it or close it ---
        if (presetDropdownOpen)
        {
            const bool handled = handleDropdownClick(mx, my);
            if (!handled)
                presetDropdownOpen = false;
            repaint();
            return true;
        }

        // --- Control bar (preset button / + New / Save) ---
        if (my >= kTopBarHeight && my < kTopBarHeight + kControlBarHeight)
        {
            return handleControlBarClick(mx, my);
        }

        // --- Scrollbars (issue #3) ---
        // Must come before the palette's own row hit-test below: the
        // palette bar sits inside the palette column, on top of a row.
        if (handleScrollbarPress(mx, my))
            return true;

        // --- Palette: press-and-hold starts a potential drag ---
        if (mx < kPaletteWidth && my > kTopBarHeight + kControlBarHeight)
        {
            for (const PaletteRow& row : kPaletteRows)
            {
                const float itemY = row.y + paletteScrollOffset;
                if (row.isHeader || my < itemY || my >= itemY + row.height)
                    continue;

                paletteDraggingPedal = row.pedalIndex;
                paletteDragMoved = false;
                paletteDragStartX = mx;
                paletteDragStartY = my;
                paletteDragCurrentX = mx;
                paletteDragCurrentY = my;
                return true;
            }
            return false;
        }

        // --- Input panel: fixed in the sidebar column, not scrolled - just the Gain knob ---
        {
            const float sidebarX = viewWidth() - kSidebarWidth - 20.0f;
            if (my >= kRackTop && my < kRackTop + kInputPanelH && mx >= sidebarX && mx <= sidebarX + kSidebarWidth)
            {
                const float knobCenterY = kRackTop + kModuleHeaderH + kKnobCenterYOffset;
                const float knobX = sidebarX + 50.0f;

                const float chipX = knobX - kValueChipW * 0.5f;
                const float chipY = knobCenterY + kKnobRadius + kValueChipGap;
                if (mx >= chipX && mx <= chipX + kValueChipW && my >= chipY && my <= chipY + kValueChipH)
                {
                    startKnobEdit(kInputPedalIndex, 0);
                    return true;
                }

                const float dx = mx - knobX;
                const float dy = my - knobCenterY;
                if (dx * dx + dy * dy <= kKnobRadius * kKnobRadius)
                {
                    // A double-click types an exact value instead (issue
                    // #4) - see knobDoubleClicked().
                    if (knobDoubleClicked(kInputPedalIndex, 0))
                        return true;

                    draggingKnobPedal = kInputPedalIndex;
                    draggingKnobIndex = 0;
                    draggingKnobStartY = my;
                    draggingKnobStartValue = paramValues[kParamInputGain];
                    editParameter(kParamInputGain, true);
                    return true;
                }

                return true; // swallow clicks elsewhere on the panel (e.g. the meter)
            }
        }

        // --- Status sidebar: the "Details" link next to the NAM model ---
        // drawStatusSidebar() publishes this rect while drawing, so the click
        // target is exactly the text that was on screen (same discipline as
        // every other control in this file).
        if (namDetailsVisible &&
            mx >= namDetailsX && mx <= namDetailsX + namDetailsW &&
            my >= namDetailsY && my <= namDetailsY + namDetailsH)
        {
            openTone3000ForPath(loadedNamPath());
            return true;
        }

        // --- Module clicks (knobs / switch / remove / drag handle) ---
        const std::vector<int> order = getActiveOrder();
        float y = kPedalRackTop + scrollOffset;

        for (size_t slot = 0; slot < order.size(); ++slot)
        {
            const int pedalIndex = order[slot];
            const PedalDef& def = kPedalDefs[pedalIndex];
            const float moduleH = kPedalCardH;
            const float moduleW = rackModuleWidth(viewWidth());
            // Hit-test where the card is actually drawn, including any
            // in-flight reflow glide (moduleAnimOffset) - otherwise a knob
            // clicked mid-slide would land on whichever card now occupies
            // the old layout slot instead.
            const float cardY = y + moduleAnimOffset[pedalIndex];

            if (my >= cardY && my < cardY + moduleH && mx >= kModuleLeft && mx <= kModuleLeft + moduleW)
            {
                // The bypass rocker+LED toggle in the header (see
                // drawModuleCard()/drawHeaderToggle()) - a rect hit
                // region matching what's actually drawn there, sitting
                // just left of the remove button.
                const float toggleX = kModuleLeft + moduleW - kRemoveSize - 12.0f - 10.0f - kHeaderToggleW;
                const float toggleY = cardY + (kModuleHeaderH - kHeaderToggleH) * 0.5f;
                if (mx >= toggleX - 4.0f && mx <= toggleX + kHeaderToggleW + 4.0f &&
                    my >= toggleY - 4.0f && my <= toggleY + kHeaderToggleH + 4.0f)
                {
                    const int bypassParam = def.bypassParam;
                    const bool currentlyBypassed = paramValues[bypassParam] > 0.5f;
                    editParameter(bypassParam, true);
                    setParameterValue(bypassParam, currentlyBypassed ? 0.0f : 1.0f);
                    paramValues[bypassParam] = currentlyBypassed ? 0.0f : 1.0f;
                    editParameter(bypassParam, false);
                    repaint();
                    return true;
                }

                const float rx = kModuleLeft + moduleW - kRemoveSize - 12.0f;
                const float ry = cardY + (kModuleHeaderH - kRemoveSize) * 0.5f;
                if (mx >= rx && mx <= rx + kRemoveSize && my >= ry && my <= ry + kRemoveSize)
                {
                    togglePedalPresence(pedalIndex);
                    return true;
                }

                if (def.hasEqCurve)
                {
                    // Same graph rect drawEqCurve() draws into - see its
                    // own call in drawModuleCard().
                    const float gx = kModuleLeft + 16.0f;
                    const float gy = cardY + kModuleHeaderH + 6.0f;
                    const float gw = moduleW - 32.0f;
                    const float gh = kKnobAreaH - 12.0f;
                    for (int i = 0; i < 3; ++i)
                    {
                        const float px = eqFreqToX(paramValues[kEqBands[i].freqParam], gx, gw);
                        const float py = eqGainToY(paramValues[kEqBands[i].gainParam], gy, gh);
                        const float dx = mx - px;
                        const float dy = my - py;
                        if (dx * dx + dy * dy <= 9.0f * 9.0f)
                        {
                            eqDraggingBand = i;
                            eqDragStartX = mx;
                            eqDragStartY = my;
                            eqDragStartFreq = paramValues[kEqBands[i].freqParam];
                            eqDragStartGainDB = paramValues[kEqBands[i].gainParam];
                            editParameter(kEqBands[i].freqParam, true);
                            editParameter(kEqBands[i].gainParam, true);
                            return true;
                        }
                    }
                }
                else
                {
                    const float knobCenterY = cardY + kModuleHeaderH + kKnobCenterYOffset;
                    float knobX = kModuleLeft + 50.0f;
                    for (size_t k = 0; k < def.knobs.size(); ++k)
                    {
                        // The value readout chip - click it to type an exact value.
                        const float chipX = knobX - kValueChipW * 0.5f;
                        const float chipY = knobCenterY + kKnobRadius + kValueChipGap;
                        if (mx >= chipX && mx <= chipX + kValueChipW && my >= chipY && my <= chipY + kValueChipH)
                        {
                            startKnobEdit(pedalIndex, static_cast<int>(k));
                            return true;
                        }

                        const float dx = mx - knobX;
                        const float dy = my - knobCenterY;
                        if (dx * dx + dy * dy <= kKnobRadius * kKnobRadius)
                        {
                            // A double-click types an exact value instead
                            // (issue #4) - see knobDoubleClicked().
                            if (knobDoubleClicked(pedalIndex, static_cast<int>(k)))
                                return true;

                            draggingKnobPedal = pedalIndex;
                            draggingKnobIndex = static_cast<int>(k);
                            draggingKnobStartY = my;
                            draggingKnobStartValue = paramValues[def.knobs[k].paramIndex];
                            editParameter(def.knobs[k].paramIndex, true);
                            return true;
                        }
                        knobX += kKnobSpacing;
                    }

                    if (def.hasFileLoader)
                    {
                        const float btnY = knobCenterY - kFileLoaderH * 0.5f;
                        if (mx >= knobX && mx <= knobX + kFileLoaderW && my >= btnY && my <= btnY + kFileLoaderH)
                        {
                            requestStateFile(def.stateKey);
                            return true;
                        }

                        const bool hasMyFiles = std::strcmp(def.stateKey, kNamModelStateKey) == 0;
                        if (hasMyFiles)
                        {
                            float x, y2, w, h;
                            myFilesRect(knobX, knobCenterY, x, y2, w, h);
                            if (mx >= x && mx <= x + w && my >= y2 && my <= y2 + h)
                            {
                                openMyFiles();
                                return true;
                            }
                        }

                        for (const bool next : { false, true })
                        {
                            float stepX, stepY, stepW, stepH;
                            fileStepRect(knobX, knobCenterY, next, hasMyFiles, stepX, stepY, stepW, stepH);
                            if (mx >= stepX && mx <= stepX + stepW && my >= stepY && my <= stepY + stepH)
                            {
                                stepStateFile(def.stateKey, next);
                                return true;
                            }
                        }

                        // The TONE3000 button sits right after the file
                        // loader on the same row; same rect
                        // drawTone3000CardButton() draws into.
                        if (isTone3000Slot(def))
                        {
                            float toneX = 0.0f, toneY = 0.0f;
                            tone3000CardButtonRect(knobX, knobCenterY, toneX, toneY);
                            if (mx >= toneX && mx <= toneX + kTone3000CardButtonW &&
                                my >= toneY && my <= toneY + kFileLoaderH)
                            {
                                openTone3000(std::strcmp(def.stateKey, kNamModelStateKey) == 0);
                                return true;
                            }
                        }
                    }
                }

                // Any other press on the card only arms a potential drag:
                // nothing moves, no Position edit gesture opens and the
                // chain order stays put until the pointer actually travels
                // past kDragThreshold - see onMotion(). Previously the card
                // was marked dragged on mousedown itself, which made the
                // rest of the rack close the gap (and even fling the held
                // card to the end on the first 1px jitter) before the user
                // had really dragged anything.
                pendingModuleDragIndex = pedalIndex;
                pendingModuleDragStartX = mx;
                pendingModuleDragStartY = my;
                pendingModuleDragCardStartY = cardY;
                return true;
            }

            y += moduleH + kModuleGap;
        }

        return false;
    }

    bool onMotion(const MotionEvent& ev) override
    {
        const float mx = static_cast<float>(ev.pos.getX()) / viewScale();
        const float my = static_cast<float>(ev.pos.getY()) / viewScale();
        lastMouseX = mx;
        lastMouseY = my;

        if (paletteDraggingPedal >= 0)
        {
            paletteDragCurrentX = mx;
            paletteDragCurrentY = my;
            if (!paletteDragMoved)
            {
                const float dx = mx - paletteDragStartX;
                const float dy = my - paletteDragStartY;
                if (dx * dx + dy * dy > kDragThreshold * kDragThreshold)
                    paletteDragMoved = true;
            }
            repaint();
            return true;
        }

        if (draggingScrollbar != 0)
        {
            applyScrollbarDrag(my);
            return true;
        }

        if (draggingKnobPedal >= 0)
        {
            const KnobDef& knob = resolveKnob(draggingKnobPedal, draggingKnobIndex);
            const float deltaPixels = draggingKnobStartY - my;

            // Once the pointer has really moved this is a drag, not the
            // first half of a double-click - see knobDoubleClicked().
            if (std::fabs(deltaPixels) > kKnobDoubleClickSlop)
                knobDragMoved = true;

            const float range = knob.maxVal - knob.minVal;
            float newValue = draggingKnobStartValue + (deltaPixels / kKnobDragSensitivity) * range;
            newValue = std::max(knob.minVal, std::min(knob.maxVal, newValue));

            setParameterValue(knob.paramIndex, newValue);
            paramValues[knob.paramIndex] = newValue;
            displayValues[knob.paramIndex] = newValue;
            repaint();
            return true;
        }

        if (eqDraggingBand >= 0)
        {
            const EqBandDef& band = kEqBands[eqDraggingBand];
            const float gw = rackModuleWidth(viewWidth()) - 32.0f;
            const float gh = kKnobAreaH - 12.0f;
            const float logRange = std::log10(kEqGraphMaxHz) - std::log10(kEqGraphMinHz);

            const float deltaLog = ((mx - eqDragStartX) / gw) * logRange;
            float newFreq = std::pow(10.0f, std::log10(eqDragStartFreq) + deltaLog);
            newFreq = std::max(band.freqMin, std::min(band.freqMax, newFreq));

            const float deltaGain = ((eqDragStartY - my) / gh) * (2.0f * kEqGainRangeDB);
            float newGain = eqDragStartGainDB + deltaGain;
            newGain = std::max(-kEqGainRangeDB, std::min(kEqGainRangeDB, newGain));

            setParameterValue(band.freqParam, newFreq);
            paramValues[band.freqParam] = newFreq;
            displayValues[band.freqParam] = newFreq;
            setParameterValue(band.gainParam, newGain);
            paramValues[band.gainParam] = newGain;
            displayValues[band.gainParam] = newGain;
            repaint();
            return true;
        }

        // A press on a card body only becomes a reorder drag after the
        // pointer travels past the same threshold the palette drag uses.
        // Below it the press is consumed and nothing on the rack moves.
        if (pendingModuleDragIndex >= 0 && draggingModuleIndex < 0)
        {
            const float dx = mx - pendingModuleDragStartX;
            const float dy = my - pendingModuleDragStartY;
            if (dx * dx + dy * dy <= kDragThreshold * kDragThreshold)
                return true;
            beginModuleDrag(my);
        }

        if (draggingModuleIndex >= 0)
        {
            // The held card floats under the cursor; it keeps its grab
            // point on the pointer. Its slot stays as a visible landing
            // well in the rack, and updateModuleDragTarget() only moves
            // the card to a neighbouring slot once its centre actually
            // crosses that slot's centre - other cards glide out of the
            // way via moduleAnimOffset instead of jumping when the press
            // first lands.
            dragModuleCurrentY = my - dragModuleGrabOffsetY;
            updateModuleDragTarget();
            repaint();
            return true;
        }

        // Nothing is being dragged - just repaint so hover-driven visuals
        // (dropdown row highlight, per-card remove-button hover) stay live.
        repaint();
        return false;
    }

    bool onScroll(const ScrollEvent& ev) override
    {
        // While the TONE3000 dialog is open its own lists own the wheel -
        // otherwise scrolling over the model picker would also scroll the
        // pedal rack behind it.
        if (tone3000Open)
        {
            const Tone3000Geom g = tone3000Geom();
            const float delta = static_cast<float>(ev.delta.getY()) * 24.0f;

            if (tone3000Tab == 1)
            {
                const float maxScroll = std::max(
                    0.0f, static_cast<float>(libraryRowCount()) * kTone3000RowH - g.listH);
                tone3000LibraryScroll = std::max(0.0f, std::min(maxScroll, tone3000LibraryScroll + delta));
            }
            else if (tone3000State.phase == AmpForgeTone3000::Phase::ChoosingModel)
            {
                const float listTop = g.bodyTop + 40.0f;
                const float maxScroll = std::max(
                    0.0f, static_cast<float>(tone3000State.tone.models.size()) * kTone3000RowH -
                              (g.bodyBottom - listTop));
                tone3000ModelScroll = std::max(0.0f, std::min(maxScroll, tone3000ModelScroll + delta));
            }

            repaint();
            return true;
        }

        if (presetDropdownOpen)
        {
            setPresetMenuScroll(presetMenuScroll - static_cast<float>(ev.delta.getY()) * 24.0f);
            repaint();
            return true;
        }

        if (static_cast<float>(ev.pos.getX()) / viewScale() < kPaletteWidth)
        {
            paletteScrollOffset += static_cast<float>(ev.delta.getY()) * 24.0f;
            clampScrollOffsets(viewHeight());
            repaint();
            return true;
        }

        scrollOffset += static_cast<float>(ev.delta.getY()) * 24.0f;
        clampScrollOffsets(viewHeight());
        repaint();
        return true;
    }

    // The host informs us here whenever a DPF State value changes -
    // whether from session restore or from our own requestStateFile()
    // (see the file-loader button handling below). We just keep a local
    // copy so the pedal card can display e.g. the loaded IR's filename.
    void stateChanged(const char* key, const char* value) override
    {
        const auto previousIt = stateValues.find(key);
        const bool changed = (previousIt == stateValues.end()) || (previousIt->second != value);
        stateValues[key] = value;

        // See kPresetImportStateKey's comment in ChainParameters.hpp - this
        // fires once the user picks a file via requestStateFile() in
        // handleControlBarClick()'s Import button. value[0]=='\0' means the
        // dialog was cancelled, not a file with an empty name.
        if (std::strcmp(key, kPresetImportStateKey) == 0 && value[0] != '\0')
            importPresetsFromFile(value);

        // Derive the NAM sidebar's architecture caption (and, on failure,
        // its toast) straight from the .nam file itself rather than from
        // anything ChainPlugin pushes back - see readNamArchitecture()'s
        // comment and kNamModelStateKey's comment in ChainParameters.hpp
        // for why: the DSP-side push this used to rely on
        // (Plugin::updateStateValue()) is a no-op on VST3 and CLAP in this
        // project's vendored DPF. This key, by contrast, is always current
        // here - DPF's file-browser glue echoes the picked path to the UI
        // directly, on every format, and session restore delivers it the
        // same way. `changed` guards against re-parsing/re-toasting on a
        // redundant re-delivery of a value we've already processed.
        if (std::strcmp(key, kNamModelStateKey) == 0 && value[0] != '\0' && changed)
        {
            namArchitecture = readNamArchitecture(value);
            if (namArchitecture.empty())
                triggerSaveToast("NAM model failed to load: " + std::filesystem::path(value).filename().string()
                    + " (unreadable, or not a valid .nam file)");
        }

        repaint();
    }

private:
    // Reads just enough of the front of a .nam file to pull out its
    // top-level "architecture" field ("WaveNet", "LSTM", "SlimmableContainer"
    // for A2 captures, ...) - the same field NamBlock::getArchitecture()
    // reports on the DSP side. Deliberately not a real JSON parser: NAM/
    // nlohmann::json are DSP-only dependencies (see CMakeLists.txt's
    // comment on FILES_DSP vs FILES_UI), and a full parse isn't worth
    // pulling those into the UI just to read one string for display. Real
    // .nam files put "architecture" within roughly the first couple KB,
    // before metadata and the (potentially many-MB) weight arrays, so a
    // small bounded prefix read plus a plain substring scan is enough.
    // Returns empty on any read failure or if the field isn't found in
    // that prefix - ChainUI::stateChanged() treats that as "this doesn't
    // look like a valid .nam file" and shows a failure toast instead of
    // marking the model as loaded.
    static std::string readNamArchitecture(const std::string& path)
    {
        std::ifstream f(path, std::ios::binary);
        if (!f)
            return {};

        std::string buf(8192, '\0');
        f.read(&buf[0], static_cast<std::streamsize>(buf.size()));
        buf.resize(static_cast<size_t>(f.gcount()));

        const size_t keyPos = buf.find("\"architecture\"");
        if (keyPos == std::string::npos)
            return {};
        const size_t colon = buf.find(':', keyPos + 14);
        if (colon == std::string::npos)
            return {};
        const size_t q1 = buf.find('"', colon + 1);
        if (q1 == std::string::npos)
            return {};
        const size_t q2 = buf.find('"', q1 + 1);
        if (q2 == std::string::npos)
            return {};
        return buf.substr(q1 + 1, q2 - q1 - 1);
    }

    // ---------------- Presets: file I/O ----------------

    // HOME is the right variable on Linux/macOS, but is typically unset for
    // a native Windows process (the project cross-compiles for Windows via
    // cmake/toolchain-mingw64.cmake) - fall back to the Windows-native
    // per-user variables before giving up and using the working directory,
    // which for a plugin DLL is often somewhere under Program Files that
    // the process can't write to.
    static std::string getUserHomeDir()
    {
        if (const char* home = std::getenv("HOME"))
            return home;
        if (const char* profile = std::getenv("USERPROFILE"))
            return profile;
        if (const char* appdata = std::getenv("APPDATA"))
            return appdata;
        return ".";
    }

    std::string getPresetsFilePath() const
    {
        const std::string dir = getUserHomeDir() + "/.config/ampforge";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir + "/user_presets.txt";
    }

    // Shared by loadCustomPresets() (reading our own user_presets.txt) and
    // importPresetsFromFile() (reading a file the user picked, which may
    // be a single exported preset or another copy of user_presets.txt
    // wholesale - both use this exact PRESET/name/values/ENDPRESET format,
    // so nothing distinguishes "our file" from "an imported file" here).
    //
    // sawNewerFormat, when provided, is set to true if the file's header
    // names a format version newer than this build understands. The caller
    // then marks its storage read-only rather than risk saving an older
    // grammar back over the user's file.
    static void parsePresetsFromStream(std::istream& f, std::vector<CustomPreset>& out,
                                       bool* sawNewerFormat = nullptr)
    {
        const AmpForgePresetFile::ParseResult result =
            AmpForgePresetFile::parse(f, kBlankPresetValues, out);
        if (sawNewerFormat != nullptr)
            *sawNewerFormat = (result == AmpForgePresetFile::ParseResult::NewerFormat);
    }

    void loadCustomPresets()
    {
        customPresets.clear();
        customPresetsReadOnly = false;
        std::ifstream f(getPresetsFilePath());
        if (!f.is_open())
            return;
        bool newerFormat = false;
        parsePresetsFromStream(f, customPresets, &newerFormat);
        customPresetsReadOnly = newerFormat;
    }

    // Where a "Export" writes a preset to - separate from the main
    // user_presets.txt (getPresetsFilePath()) since that file is our own
    // append-only store, not meant to be handed to another person/machine
    // one preset at a time. The exported file uses the exact same
    // PRESET/.../ENDPRESET format, so it (and, for that matter, a whole
    // copied-over user_presets.txt) can be handed straight back to Import.
    std::string getExportsDirPath() const
    {
        const std::string dir = getUserHomeDir() + "/.config/ampforge/exports";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir;
    }

    static std::string sanitizeFilename(const std::string& name)
    {
        std::string out;
        for (const char c : name)
            out += (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == ' ') ? c : '_';
        return out.empty() ? "preset" : out;
    }

    // Writes whatever's currently loaded (paramValues) - the same "current
    // live state" Save already captures - to its own file under
    // getExportsDirPath(), named after activePresetName. There's no native
    // "Save As" dialog available here (see importPresetsFromFile()'s
    // comment on requestStateFile() being open-only), so the exported
    // file always lands in that fixed, predictable folder; the toast tells
    // the user exactly where so they can find/rename/share it themselves.
    void exportActivePreset()
    {
        const std::string path = getExportsDirPath() + "/" + sanitizeFilename(activePresetName) + ".ampforgepreset";

        std::ofstream f(path, std::ios::trunc);
        if (!f.is_open())
        {
            triggerSaveToast("Export failed");
            return;
        }

        CustomPreset preset;
        preset.name = activePresetName;
        std::copy(paramValues, paramValues + kParamCount, preset.values);
        sanitizeOutputParams(preset.values);

        AmpForgePresetFile::write(f, std::vector<CustomPreset>{preset});

        triggerSaveToast("Exported to " + path);
    }

    // Called from stateChanged() once the user picks a file via
    // requestStateFile() (see handleControlBarClick()'s Import button).
    // Imported presets whose name collides with an existing custom preset
    // overwrite it in place, the same "same name = update" rule
    // confirmSavePreset() already applies to Save.
    void importPresetsFromFile(const std::string& path)
    {
        std::ifstream f(path);
        if (!f.is_open())
        {
            triggerSaveToast("Import failed: couldn't open file");
            return;
        }

        std::vector<CustomPreset> imported;
        parsePresetsFromStream(f, imported);

        if (imported.empty())
        {
            triggerSaveToast("No presets found in that file");
            return;
        }

        uint32_t skippedFactoryNames = 0;
        uint32_t importedCount = 0;
        std::string lastImportedName;
        for (CustomPreset p : imported)
        {
            // Same rule as confirmSavePreset()'s collision guard - an
            // imported preset that happens to share a factory preset's
            // name (e.g. re-importing an export of an untouched factory
            // preset) must not be allowed to shadow it in the dropdown.
            if (isFactoryPresetName(p.name))
            {
                ++skippedFactoryNames;
                continue;
            }

            sanitizeOutputParams(p.values);
            ++importedCount;
            lastImportedName = p.name;

            bool replaced = false;
            for (CustomPreset& existing : customPresets)
            {
                if (existing.name == p.name)
                {
                    existing = p;
                    replaced = true;
                    break;
                }
            }
            if (!replaced)
                customPresets.push_back(p);
        }

        if (importedCount == 0)
        {
            triggerSaveToast("Import failed: only factory preset names found");
            return;
        }

        const bool saved = saveCustomPresetsToFile();

        if (saved)
        {
            std::string msg = (importedCount == 1)
                ? ("Imported \"" + lastImportedName + "\"")
                : ("Imported " + std::to_string(importedCount) + " presets");
            if (skippedFactoryNames > 0)
                msg += " (" + std::to_string(skippedFactoryNames) + " skipped: factory preset name)";
            triggerSaveToast(msg);
        }
        repaint();
    }

    // Shared by saveCustomPresetsToFile() and saveFactoryOverridesToFile()
    // below - both write the exact same PRESET/name/values/ENDPRESET format
    // to their own file, just from a different vector.
    // Returns false when nothing reached the disk, so the caller can keep
    // its "Saved"/"Deleted"/"Imported" toast from overwriting the specific
    // reason this function already reported. That matters most in the
    // read-only case below: claiming "Saved" after refusing to write would
    // be actively misleading.
    static bool writePresetsToFile(const std::string& path, const std::vector<CustomPreset>& presets)
    {
        std::ofstream f(path, std::ios::trunc);
        if (!f.is_open())
            return false;
        AmpForgePresetFile::write(f, presets);
        f.flush();
        return f.good();
    }

    bool saveCustomPresetsToFile()
    {
        // Never write over a file a newer build owns - see the format
        // comment above. Saving stays in-memory only for this session and
        // the toast explains why it didn't stick.
        if (customPresetsReadOnly)
        {
            triggerSaveToast("Preset file was written by a newer AmpForge - not overwriting it");
            return false;
        }
        if (!writePresetsToFile(getPresetsFilePath(), customPresets))
        {
            triggerSaveToast("Could not write the preset file");
            return false;
        }
        return true;
    }

    // Where an edited factory preset's override values live - see
    // factoryOverrides' own comment above. Same directory/format as
    // getPresetsFilePath(), just a separate file so a factory override can
    // never collide with (or get pruned by logic scoped to) a real custom
    // preset entry.
    std::string getFactoryOverridesFilePath() const
    {
        const std::string dir = getUserHomeDir() + "/.config/ampforge";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir + "/factory_overrides.txt";
    }

    void loadFactoryOverrides()
    {
        factoryOverrides.clear();
        factoryOverridesReadOnly = false;
        std::ifstream f(getFactoryOverridesFilePath());
        if (!f.is_open())
            return;
        bool newerFormat = false;
        parsePresetsFromStream(f, factoryOverrides, &newerFormat);
        factoryOverridesReadOnly = newerFormat;
    }

    bool saveFactoryOverridesToFile()
    {
        if (factoryOverridesReadOnly)
        {
            triggerSaveToast("Factory overrides file was written by a newer AmpForge - not overwriting it");
            return false;
        }
        if (!writePresetsToFile(getFactoryOverridesFilePath(), factoryOverrides))
        {
            triggerSaveToast("Could not write the factory overrides file");
            return false;
        }
        return true;
    }

    // Where the names a user has "deleted" from the Factory section live -
    // see hiddenFactoryPresets' own comment above. Just names, one per
    // line - unlike customPresets/factoryOverrides there are no parameter
    // values to carry, so this skips the PRESET/ENDPRESET format entirely.
    std::string getHiddenPresetsFilePath() const
    {
        const std::string dir = getUserHomeDir() + "/.config/ampforge";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir + "/hidden_presets.txt";
    }

    void loadHiddenFactoryPresets()
    {
        hiddenFactoryPresets.clear();
        std::ifstream f(getHiddenPresetsFilePath());
        if (!f.is_open())
            return;
        std::string line;
        while (AmpForgePresetFile::readLine(f, line))
        {
            // Deliberately still a bare name list (no format header): a
            // header line here would be counted as a hidden preset by any
            // build that predates it. Skip one anyway so a future version
            // can add it without this build showing a bogus entry.
            if (!line.empty() && line.rfind(AmpForgePresetFile::kHeader, 0) != 0)
                hiddenFactoryPresets.push_back(line);
        }
    }

    void saveHiddenFactoryPresetsToFile() const
    {
        std::ofstream f(getHiddenPresetsFilePath(), std::ios::trunc);
        if (!f.is_open())
            return;
        for (const std::string& name : hiddenFactoryPresets)
            f << name << "\n";
    }

    bool isFactoryPresetOverridden(const std::string& name) const
    {
        for (const CustomPreset& o : factoryOverrides)
            if (o.name == name)
                return true;
        return false;
    }

    bool isFactoryPresetHidden(const std::string& name) const
    {
        for (const std::string& hidden : hiddenFactoryPresets)
            if (hidden == name)
                return true;
        return false;
    }

    // The values a factory row at index i should actually load: an
    // override if the user has edited-and-saved over it, otherwise the
    // untouched compiled-in default. Every place that loads a factory
    // preset by index (the dropdown click handler, host-driven
    // programLoaded() intentionally excepted - see its own comment) goes
    // through this instead of reading kPresets[i].values directly.
    const float* factoryPresetValues(uint32_t i) const
    {
        for (const CustomPreset& o : factoryOverrides)
            if (o.name == kPresets[i].name)
                return o.values;
        return kPresets[i].values;
    }

    // Factory rows the dropdown should actually show, in kPresets order -
    // skips whatever's in hiddenFactoryPresets. Used by both
    // handleDropdownClick() and drawPresetDropdown() so the two can't drift
    // out of sync with each other (they already share this same
    // row-counting/iteration pattern for customPresets).
    std::vector<uint32_t> visibleFactoryIndices() const
    {
        std::vector<uint32_t> out;
        out.reserve(kProgramCount);
        for (uint32_t i = 0; i < kProgramCount; ++i)
            if (!isFactoryPresetHidden(kPresets[i].name))
                out.push_back(i);
        return out;
    }

    // True if the currently active preset is a saved custom preset (as
    // opposed to a factory preset, or the blank "Untitled" canvas) - that's
    // exactly the case where Save can update it in place.
    bool isActivePresetCustom() const
    {
        for (const CustomPreset& p : customPresets)
            if (p.name == activePresetName)
                return true;
        return false;
    }

    // True if `name` belongs to one of the built-in, read-only factory
    // presets (kPresets) - used to stop a custom save from ever landing on
    // the same name, which would otherwise leave two entries with identical
    // names (one under FACTORY, one under CUSTOM) both showing as "active"
    // in the dropdown with no way to tell them apart.
    static bool isFactoryPresetName(const std::string& name)
    {
        for (uint32_t i = 0; i < kProgramCount; ++i)
            if (kPresets[i].name == name)
                return true;
        return false;
    }

    // Input Level, CPU Load and Tuner Frequency are kParameterIsOutput -
    // live sensor readings the DSP writes and the host/UI only ever reads,
    // never something a preset should capture or replay. Excluded from
    // save/export (so a file doesn't freeze whatever the meter happened to
    // read at save time) and from applyValuesArray() (so loading a preset
    // never issues a UI-initiated edit/write gesture for a parameter the
    // host contract says only the plugin itself writes).
    static bool isOutputOnlyParameter(uint32_t index)
    {
        // Keep this in sync with every kParameterIsOutput hint in
        // ChainPlugin.cpp. Buffer Size and Sample Rate belong here too:
        // they are live readings of the audio stream, not settings. Leaving
        // them out used to make Load/New zero the sidebar's Buffer Size
        // readout (it has no getSampleRate() fallback like the sample rate
        // does) and let exported presets carry a stale sample rate that
        // overrode the real one in the UI.
        return index == kParamInputLevel || index == kParamCpuLoad ||
               index == kParamTunerFrequency || index == kParamBufferSize ||
               index == kParamSampleRate;
    }

    // Zeroes the output-only slots in a kParamCount-sized values array
    // before it's written to a preset (Save/Export) or after it's read
    // back in (Import) - see isOutputOnlyParameter()'s comment above.
    static void sanitizeOutputParams(float* values)
    {
        for (uint32_t i = 0; i < kParamCount; ++i)
            if (isOutputOnlyParameter(i))
                values[i] = 0.0f;
    }

    void triggerSaveToast(const std::string& text)
    {
        saveToastText = text;
        saveToastAlpha = 1.0f;
        repaint();
    }

    // The Save button's actual behavior: if we're already on a saved custom
    // preset, just overwrite it immediately - no dialog, no risk of ending
    // up with two entries sharing a name. A factory preset also saves
    // immediately rather than opening the dialog, but as a same-named
    // override (see saveFactoryOverride()) instead of overwriting the
    // compiled-in table - that's what makes "editing" a factory preset
    // possible at all, and it can't collide with a real custom preset's
    // name either, same as the compiled-in table itself can't. Only the
    // blank "Untitled" canvas (or some other name that isn't already a
    // custom or factory preset) falls through to the naming dialog.
    void handleSaveButtonClick()
    {
        for (CustomPreset& existing : customPresets)
        {
            if (existing.name == activePresetName)
            {
                for (uint32_t i = 0; i < kParamCount; ++i)
                    existing.values[i] = paramValues[i];
                if (saveCustomPresetsToFile())
                    triggerSaveToast("Saved \"" + existing.name + "\"");
                return;
            }
        }

        if (isFactoryPresetName(activePresetName))
        {
            saveFactoryOverride(activePresetName);
            return;
        }

        savingPreset = true;
        nameInputBuffer = (activePresetName == "Untitled") ? std::string() : activePresetName;
        presetNameCaret = nameInputBuffer.size();
        presetNameSelectAll = !nameInputBuffer.empty();
        presetNameCaretOn = true;
        presetNameCaretTimer = 0.0f;
    }

    // Writes paramValues as a same-named override for factory preset `name`
    // - see factoryOverrides' own comment. Mirrors handleSaveButtonClick()'s
    // own "update in place, no dialog" behavior for a custom preset above.
    void saveFactoryOverride(const std::string& name)
    {
        for (CustomPreset& existing : factoryOverrides)
        {
            if (existing.name == name)
            {
                for (uint32_t i = 0; i < kParamCount; ++i)
                    existing.values[i] = paramValues[i];
                sanitizeOutputParams(existing.values);
                if (saveFactoryOverridesToFile())
                    triggerSaveToast("Saved changes to \"" + name + "\"");
                return;
            }
        }

        CustomPreset p;
        p.name = name;
        for (uint32_t i = 0; i < kParamCount; ++i)
            p.values[i] = paramValues[i];
        sanitizeOutputParams(p.values);
        factoryOverrides.push_back(p);
        if (saveFactoryOverridesToFile())
            triggerSaveToast("Saved changes to \"" + name + "\"");
    }

    void deleteActiveCustomPreset()
    {
        for (size_t i = 0; i < customPresets.size(); ++i)
        {
            if (customPresets[i].name == activePresetName)
            {
                const std::string deletedName = customPresets[i].name;
                customPresets.erase(customPresets.begin() + static_cast<long>(i));
                const bool saved = saveCustomPresetsToFile();
                activePresetName = "Untitled";
                if (saved)
                    triggerSaveToast("Deleted \"" + deletedName + "\"");
                return;
            }
        }
    }

    // Called for the Delete button when a factory preset - not a custom one
    // (see deleteActiveCustomPreset() above) - is active. The compiled-in
    // table itself can never actually lose an entry, so this is a
    // two-step, fully reversible action instead: on an *edited* factory
    // preset (has an override), Delete just discards that override,
    // snapping it back to the exact factory default while leaving the row
    // itself right where it was; on an already-pristine one, Delete hides
    // it from this dropdown entirely (see visibleFactoryIndices()),
    // reversible via the "Restore Hidden" row at the bottom of the Factory
    // section (see restoreHiddenFactoryPresets()). Nothing here can ever
    // permanently lose factory content.
    void deleteActiveFactoryPreset()
    {
        const std::string name = activePresetName;

        for (size_t i = 0; i < factoryOverrides.size(); ++i)
        {
            if (factoryOverrides[i].name == name)
            {
                factoryOverrides.erase(factoryOverrides.begin() + static_cast<long>(i));
                const bool saved = saveFactoryOverridesToFile();
                activePresetName = "Untitled";
                if (saved)
                    triggerSaveToast("Reverted \"" + name + "\" to its factory default");
                return;
            }
        }

        hiddenFactoryPresets.push_back(name);
        saveHiddenFactoryPresetsToFile();
        activePresetName = "Untitled";
        triggerSaveToast("Removed \"" + name + "\" - see Restore Hidden in the Factory list");
    }

    void restoreHiddenFactoryPresets()
    {
        const size_t n = hiddenFactoryPresets.size();
        if (n == 0)
            return;
        hiddenFactoryPresets.clear();
        saveHiddenFactoryPresetsToFile();
        triggerSaveToast(n == 1 ? "Restored 1 hidden preset" : ("Restored " + std::to_string(n) + " hidden presets"));
        repaint();
    }

    void confirmSavePreset()
    {
        if (nameInputBuffer.empty())
            return;

        // Saving under a name that already exists in the custom list updates
        // that preset in place instead of piling up duplicate entries - this
        // is a safety net for the naming dialog; the common "just update
        // what I already had loaded" case is handled instantly by
        // handleSaveButtonClick() without ever opening this dialog.
        for (CustomPreset& existing : customPresets)
        {
            if (existing.name == nameInputBuffer)
            {
                for (uint32_t i = 0; i < kParamCount; ++i)
                    existing.values[i] = paramValues[i];
                sanitizeOutputParams(existing.values);
                const bool saved = saveCustomPresetsToFile();

                activePresetName = existing.name;
                savingPreset = false;
                presetNameSelectAll = false;
                nameInputBuffer.clear();
                if (saved)
                    triggerSaveToast("Saved \"" + existing.name + "\"");
                return;
            }
        }

        // Refuse to create a custom preset that shadows a factory one by
        // name - the dropdown has no way to show two same-named rows as
        // distinct, so both would render "active" at once with no way to
        // tell them apart or to ever reach the factory original again by
        // name. Leave the dialog open so the user can pick another name.
        if (isFactoryPresetName(nameInputBuffer))
        {
            triggerSaveToast("\"" + nameInputBuffer + "\" is a factory preset name - use a different name");
            return;
        }

        CustomPreset p;
        p.name = nameInputBuffer;
        for (uint32_t i = 0; i < kParamCount; ++i)
            p.values[i] = paramValues[i];
        sanitizeOutputParams(p.values);
        customPresets.push_back(p);
        const bool saved = saveCustomPresetsToFile();

        activePresetName = p.name;
        savingPreset = false;
        presetNameSelectAll = false;
        nameInputBuffer.clear();
        if (saved)
            triggerSaveToast("Saved \"" + p.name + "\"");
    }

    void applyValuesArray(const float* values)
    {
        for (uint32_t i = 0; i < kParamCount; ++i)
        {
            if (isOutputOnlyParameter(i))
                continue;
            editParameter(i, true);
            setParameterValue(i, values[i]);
            paramValues[i] = values[i];
            editParameter(i, false);
        }
        // A preset switch is an instant snapshot, not a per-pedal add/remove -
        // make sure no card is left mid-fade from before the switch.
        for (int i = 0; i < kPedalDefCount; ++i)
        {
            moduleRemoving[i] = false;
            moduleAlpha[i] = 1.0f;
            moduleAnimOffset[i] = 0.0f;
        }
        settlingModuleIndex = -1;
        repaint();
    }

    // Loading a preset (factory, custom, or blank) invalidates whatever was
    // captured in the A/B slots - without this, picking a different preset
    // while "A" is active leaves B's old snapshot pointing at the previous
    // preset, so the first switch to B silently jumps back to it (chain,
    // knobs and all) while the preset name label keeps showing the one you
    // just picked. Resetting here means A and B both start out identical
    // to whatever preset was just loaded, same as a fresh app launch.
    // Call after activePresetName is already set to whatever was just
    // loaded - both slots start out identical to it, name included, same
    // as switchABSlot()'s own "first visit" seeding below.
    void resetABCompare()
    {
        abActiveSlot = 'A';
        abHasSnapshotA = false;
        abHasSnapshotB = false;
        abPresetNameA = activePresetName;
        abPresetNameB = activePresetName;
    }

    // Switches the "active" A/B slot: saves the current live chain - and
    // which preset name it's currently under - into whichever slot we're
    // leaving (so in-progress tweaks, and any renaming from Save, are
    // never lost, matching how DAWs' own A/B compare buttons behave), then
    // loads the target slot - or, the first time a slot is visited, just
    // seeds it as a copy of what's currently playing, so the user starts
    // from an identical-sounding B and can tweak away before comparing
    // back to A.
    void switchABSlot(char target)
    {
        if (target == abActiveSlot)
            return;

        float* fromSnap = (abActiveSlot == 'A') ? abSnapshotA : abSnapshotB;
        std::string& fromName = (abActiveSlot == 'A') ? abPresetNameA : abPresetNameB;
        for (uint32_t i = 0; i < kParamCount; ++i)
            fromSnap[i] = paramValues[i];
        fromName = activePresetName;
        if (abActiveSlot == 'A') abHasSnapshotA = true; else abHasSnapshotB = true;

        float* toSnap = (target == 'A') ? abSnapshotA : abSnapshotB;
        std::string& toName = (target == 'A') ? abPresetNameA : abPresetNameB;
        bool& toHasSnapshot = (target == 'A') ? abHasSnapshotA : abHasSnapshotB;
        if (toHasSnapshot)
        {
            applyValuesArray(toSnap);
            activePresetName = toName;
        }
        else
        {
            for (uint32_t i = 0; i < kParamCount; ++i)
                toSnap[i] = fromSnap[i];
            toName = fromName;
            toHasSnapshot = true;
            // activePresetName is already correct: the target is seeded as
            // an exact copy, name included, of the slot we just left.
        }

        abActiveSlot = target;
    }

    void applyBlankPreset()
    {
        resetABCompare();
        applyValuesArray(kBlankPresetValues);
        activePresetName = "Untitled";
        presetDropdownOpen = false;
    }

    // ---------------- Control bar / dropdown / modal ----------------

    bool handleControlBarClick(float mx, float my)
    {
        (void)my;
        const float presetBtnW = 220.0f;
        const float newBtnW = 70.0f;
        const float saveBtnW = 70.0f;
        const float deleteBtnW = 70.0f;
        const float tunerBtnW = 70.0f;
        const float abBtnW = 32.0f;
        const float exportBtnW = 70.0f;
        const float importBtnW = 70.0f;
        const float gap = 8.0f;
        float x = 12.0f;

        if (mx >= x && mx <= x + presetBtnW)
        {
            presetDropdownOpen = !presetDropdownOpen;
            if (presetDropdownOpen)
                scrollPresetMenuToActive();
            return true;
        }
        x += presetBtnW + gap;

        if (mx >= x && mx <= x + newBtnW)
        {
            applyBlankPreset();
            return true;
        }
        x += newBtnW + gap;

        if (mx >= x && mx <= x + saveBtnW)
        {
            handleSaveButtonClick();
            return true;
        }
        x += saveBtnW + gap;

        if (mx >= x && mx <= x + deleteBtnW)
        {
            if (isActivePresetCustom())
                deleteActiveCustomPreset();
            else if (isFactoryPresetName(activePresetName))
                deleteActiveFactoryPreset();
            return true;
        }
        x += deleteBtnW + gap;

        // Unreachable while the tuner's already open - the overlay's own
        // click-anywhere-to-close gate in onMouse() intercepts first.
        if (mx >= x && mx <= x + tunerBtnW)
        {
            openTuner();
            return true;
        }
        x += tunerBtnW + gap;

        if (mx >= x && mx <= x + abBtnW)
        {
            switchABSlot('A');
            return true;
        }
        x += abBtnW + 2.0f;

        if (mx >= x && mx <= x + abBtnW)
        {
            switchABSlot('B');
            return true;
        }
        x += abBtnW + gap;

        if (mx >= x && mx <= x + exportBtnW)
        {
            exportActivePreset();
            return true;
        }
        x += exportBtnW + gap;

        if (mx >= x && mx <= x + importBtnW)
        {
            requestStateFile(kPresetImportStateKey);
            return true;
        }

        return false;
    }

    // The preset menu scrolls once it has more rows than fit in the window.
    float presetMenuContentHeight() const
    {
        const std::size_t restoreRow = hiddenFactoryPresets.empty() ? 0 : 1;
        const std::size_t customRows = customPresets.empty() ? 0 : 1 + customPresets.size();
        return kDropdownRowH * static_cast<float>(1 + visibleFactoryIndices().size() + restoreRow + customRows);
    }

    float presetMenuHeight() const
    {
        const float room = viewHeight() - kTopBarHeight - kControlBarHeight - 12.0f;
        return std::min(presetMenuContentHeight(), std::max(kDropdownRowH, room));
    }

    void setPresetMenuScroll(float scroll)
    {
        presetMenuScroll = std::clamp(scroll, 0.0f, presetMenuContentHeight() - presetMenuHeight());
    }

    // Opens the menu with the active preset in view.
    void scrollPresetMenuToActive()
    {
        std::size_t row = 1; // below the "Factory" header
        float activeY = 0.0f;
        for (const uint32_t i : visibleFactoryIndices())
        {
            if (activePresetName == kPresets[i].name)
                activeY = static_cast<float>(row) * kDropdownRowH;
            ++row;
        }
        row += hiddenFactoryPresets.empty() ? 1 : 2; // "Restore Hidden" and the "Custom" header
        for (const CustomPreset& preset : customPresets)
        {
            if (activePresetName == preset.name)
                activeY = static_cast<float>(row) * kDropdownRowH;
            ++row;
        }
        setPresetMenuScroll(activeY - (presetMenuHeight() - kDropdownRowH) * 0.5f);
    }

    bool handleDropdownClick(float mx, float my)
    {
        // Clamp first: the window may have been resized or the row list may
        // have shrunk (e.g. "Restore Hidden") while the menu stayed open, so
        // hit-testing must use the same clamped offset the drawing does.
        setPresetMenuScroll(presetMenuScroll);

        const float dropX = 12.0f;
        const float dropY = kTopBarHeight + kControlBarHeight;
        const float dropW = 220.0f;
        const std::vector<uint32_t> visibleFactory = visibleFactoryIndices();
        const float dropH = presetMenuHeight();

        // Bounding box check on both axes - previously only X was checked,
        // so any click below the dropdown but still under its X range (e.g.
        // on a palette pedal, since the palette sits at the same X) was
        // silently swallowed as "inside the dropdown" without closing it,
        // making the menu feel stuck/unresponsive.
        if (mx < dropX || mx > dropX + dropW || my < dropY || my >= dropY + dropH)
            return false;

        float rowY = dropY - presetMenuScroll + kDropdownRowH; // skip "Factory" header row
        for (uint32_t i : visibleFactory)
        {
            if (my >= rowY && my < rowY + kDropdownRowH)
            {
                resetABCompare();
                applyValuesArray(factoryPresetValues(i));
                activePresetName = kPresets[i].name;
                presetDropdownOpen = false;
                return true;
            }
            rowY += kDropdownRowH;
        }

        if (!hiddenFactoryPresets.empty())
        {
            if (my >= rowY && my < rowY + kDropdownRowH)
            {
                restoreHiddenFactoryPresets();
                return true;
            }
            rowY += kDropdownRowH;
        }

        if (!customPresets.empty())
        {
            rowY += kDropdownRowH; // "Custom" header row
            for (size_t ci = 0; ci < customPresets.size(); ++ci)
            {
                if (my >= rowY && my < rowY + kDropdownRowH)
                {
                    resetABCompare();
                    applyValuesArray(customPresets[ci].values);
                    activePresetName = customPresets[ci].name;
                    presetDropdownOpen = false;
                    return true;
                }
                rowY += kDropdownRowH;
            }
        }

        return true; // inside the box, but on a header row / gap - consume
    }

    // ---------------- Standalone audio settings ----------------

    static std::string safeString(const char* s)
    {
        return (s != nullptr) ? std::string(s) : std::string();
    }

    void setAudioSettingsMessage(const std::string& text, bool isError)
    {
        audioSettingsMessage = text;
        audioSettingsMessageIsError = isError;
    }

    // Re-reads everything the panel displays. Called when it first opens and
    // periodically while it stays open, so ports that appear/disappear
    // outside the app (a USB interface being plugged in, PipeWire renaming
    // nodes, ...) show up without making the user close and reopen it.
    void refreshAudioSettings()
    {
        if (!standaloneAudioAvailable)
            return;

        ampforgeStandaloneAudioRefresh();

        audioInputOptions.clear();
        audioInputOptions.emplace_back(); // index 0 = disconnected
        const int inputCount = ampforgeStandaloneAudioGetInputPortCount();
        for (int i = 0; i < inputCount; ++i)
        {
            const std::string name = safeString(ampforgeStandaloneAudioGetInputPortName(i));
            if (!name.empty())
                audioInputOptions.push_back(name);
        }

        audioOutputOptions.clear();
        audioOutputOptions.emplace_back();
        const int outputCount = ampforgeStandaloneAudioGetOutputPortCount();
        for (int i = 0; i < outputCount; ++i)
        {
            const std::string name = safeString(ampforgeStandaloneAudioGetOutputPortName(i));
            if (!name.empty())
                audioOutputOptions.push_back(name);
        }

        auto findCurrent = [](const std::vector<std::string>& options, const std::string& current) -> int
        {
            for (size_t i = 0; i < options.size(); ++i)
                if (options[i] == current)
                    return static_cast<int>(i);
            return -1;
        };

        const std::string currentInput = safeString(ampforgeStandaloneAudioGetInputPort());
        audioInputIndex = findCurrent(audioInputOptions, currentInput);
        if (audioInputIndex < 0)
        {
            if (!currentInput.empty())
            {
                audioInputOptions.push_back(currentInput);
                audioInputIndex = static_cast<int>(audioInputOptions.size()) - 1;
            }
            else
            {
                audioInputIndex = 0;
            }
        }

        const std::string currentOutput = safeString(ampforgeStandaloneAudioGetOutputPort());
        audioOutputIndex = findCurrent(audioOutputOptions, currentOutput);
        if (audioOutputIndex < 0)
        {
            if (!currentOutput.empty())
            {
                audioOutputOptions.push_back(currentOutput);
                audioOutputIndex = static_cast<int>(audioOutputOptions.size()) - 1;
            }
            else
            {
                audioOutputIndex = 0;
            }
        }

        audioSettingsNextRefresh = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(static_cast<int>(kAudioSettingsRefreshSec * 1000.0f));
    }

    void openAudioSettings()
    {
        audioSettingsOpen = true;
        setAudioSettingsMessage(std::string(), false);
        refreshAudioSettings();
        repaint();
    }

    void cycleAudioBufferSize(int direction)
    {
        const int current = ampforgeStandaloneAudioGetBufferSize();
        const int count = static_cast<int>(sizeof(kAudioBufferSizes) / sizeof(kAudioBufferSizes[0]));

        int index = -1;
        for (int i = 0; i < count; ++i)
            if (kAudioBufferSizes[i] == current)
                index = i;

        if (index < 0)
        {
            // Uncommon current value - land on the nearest entry in the
            // requested direction instead of jumping to an arbitrary end.
            index = (direction < 0) ? 0 : count - 1;
            if (direction > 0)
            {
                for (int i = 0; i < count; ++i)
                    if (kAudioBufferSizes[i] > current) { index = i; break; }
            }
            else
            {
                for (int i = count - 1; i >= 0; --i)
                    if (kAudioBufferSizes[i] < current) { index = i; break; }
            }
        }
        else
        {
            index = (index + direction + count) % count;
        }

        const int requested = kAudioBufferSizes[index];
        if (ampforgeStandaloneAudioSetBufferSize(requested))
            setAudioSettingsMessage("Requested buffer size: " + std::to_string(requested) + " samples", false);
        else
            setAudioSettingsMessage("Could not change buffer size - the audio server refused it.", true);

        refreshAudioSettings();
        repaint();
    }

    void cycleAudioSampleRate(int direction)
    {
        const int current = ampforgeStandaloneAudioGetSampleRate();
        const int count = static_cast<int>(sizeof(kAudioSampleRates) / sizeof(kAudioSampleRates[0]));

        int index = -1;
        for (int i = 0; i < count; ++i)
            if (kAudioSampleRates[i] == current)
                index = i;

        if (index < 0)
        {
            index = (direction < 0) ? 0 : count - 1;
            if (direction > 0)
            {
                for (int i = 0; i < count; ++i)
                    if (kAudioSampleRates[i] > current) { index = i; break; }
            }
            else
            {
                for (int i = count - 1; i >= 0; --i)
                    if (kAudioSampleRates[i] < current) { index = i; break; }
            }
        }
        else
        {
            index = (index + direction + count) % count;
        }

        const int requested = kAudioSampleRates[index];
        if (ampforgeStandaloneAudioSetSampleRate(requested))
            setAudioSettingsMessage("Requested " + std::to_string(requested) + " Hz from the audio server", false);
        else
            setAudioSettingsMessage("This audio server fixes its sample rate at startup - change it in qjackctl/PipeWire.", true);

        refreshAudioSettings();
        repaint();
    }

    void cycleAudioPort(bool input, int direction)
    {
        std::vector<std::string>& options = input ? audioInputOptions : audioOutputOptions;
        int& index = input ? audioInputIndex : audioOutputIndex;

        if (options.empty())
        {
            setAudioSettingsMessage(input ? "No input ports available." : "No output ports available.", true);
            return;
        }

        const int count = static_cast<int>(options.size());
        index = (index + direction + count) % count;
        const std::string& selected = options[static_cast<size_t>(index)];

        const bool ok = input
            ? ampforgeStandaloneAudioSetInputPort(selected.empty() ? nullptr : selected.c_str())
            : ampforgeStandaloneAudioSetOutputPort(selected.empty() ? nullptr : selected.c_str());

        if (!ok)
        {
            setAudioSettingsMessage("Could not change that connection.", true);
        }
        else if (selected.empty())
        {
            setAudioSettingsMessage(input ? "Input disconnected" : "Output disconnected", false);
        }
        else
        {
            setAudioSettingsMessage((input ? "Input: " : "Output: ") + selected, false);
        }

        refreshAudioSettings();
        repaint();
    }

    bool audioSettingsArrowHit(float mx, float my, float boxX, float boxY, int row,
                               int& direction) const
    {
        const float rowY = boxY + kAudioSettingsRowsTop + row * kAudioSettingsRowH;
        const float arrowW = 28.0f, arrowH = 26.0f;
        const float rightX = boxX + kAudioSettingsBoxW - 20.0f - arrowW;
        const float leftX = rightX - 6.0f - arrowW;
        const float arrowY = rowY + (kAudioSettingsRowH - arrowH) * 0.5f;

        if (my >= arrowY && my <= arrowY + arrowH)
        {
            if (mx >= leftX && mx <= leftX + arrowW) { direction = -1; return true; }
            if (mx >= rightX && mx <= rightX + arrowW) { direction = 1; return true; }
        }
        return false;
    }

    void handleAudioSettingsClick(float mx, float my)
    {
        const float boxX = (viewWidth() - kAudioSettingsBoxW) * 0.5f;
        const float boxY = (viewHeight() - kAudioSettingsBoxH) * 0.5f;

        if (mx < boxX || mx > boxX + kAudioSettingsBoxW || my < boxY || my > boxY + kAudioSettingsBoxH)
        {
            audioSettingsOpen = false;
            repaint();
            return;
        }

        const float btnW = 100.0f, btnH = 34.0f;
        const float closeX = boxX + kAudioSettingsBoxW - btnW - 18.0f;
        const float closeY = boxY + kAudioSettingsBoxH - btnH - 18.0f;
        if (mx >= closeX && mx <= closeX + btnW && my >= closeY && my <= closeY + btnH)
        {
            audioSettingsOpen = false;
            repaint();
            return;
        }

        int direction = 0;
        if (audioSettingsArrowHit(mx, my, boxX, boxY, 0, direction))
            cycleAudioSampleRate(direction);
        else if (audioSettingsArrowHit(mx, my, boxX, boxY, 1, direction))
            cycleAudioBufferSize(direction);
        else if (audioSettingsArrowHit(mx, my, boxX, boxY, 2, direction))
            cycleAudioPort(true, direction);
        else if (audioSettingsArrowHit(mx, my, boxX, boxY, 3, direction))
            cycleAudioPort(false, direction);
    }

    // ---------------- Standalone updater ----------------

    void openUpdateDialog()
    {
        updateDialogOpen = true;
        // Pull the newest snapshot immediately so the dialog never shows the
        // values from a previous open for a frame.
        updateInfo = updateChecker.info();
        updateInstall = updateChecker.lastInstall();
        updateSeenRevision = updateInfo.revision;
        updateInstallSeenRevision = updateInstall.revision;
        repaint();
    }

    void handleUpdateClick(float mx, float my)
    {
        const float boxX = (viewWidth() - kUpdateBoxW) * 0.5f;
        const float boxY = (viewHeight() - kUpdateBoxH) * 0.5f;

        // Clicking the dimmed backdrop closes it, like the audio panel.
        if (mx < boxX || mx > boxX + kUpdateBoxW || my < boxY || my > boxY + kUpdateBoxH)
        {
            updateDialogOpen = false;
            repaint();
            return;
        }

        const float btnW = 120.0f, btnH = 34.0f, gap = 10.0f;
        const float btnY = boxY + kUpdateBoxH - btnH - 18.0f;
        const float closeX = boxX + kUpdateBoxW - btnW - 18.0f;
        const float releaseX = closeX - gap - btnW;
        const float installX = releaseX - gap - btnW;
        const float checkX = boxX + 18.0f;
        const float checkW = 120.0f;

        auto hit = [mx, my, btnY, btnH](float x, float w) {
            return mx >= x && mx <= x + w && my >= btnY && my <= btnY + btnH;
        };

        if (hit(closeX, btnW))
        {
            updateDialogOpen = false;
            repaint();
            return;
        }

        if (hit(releaseX, btnW) && !updateInfo.releaseUrl.empty())
        {
            AmpForgeUpdate::Checker::openReleasePage(updateInfo.releaseUrl);
            return;
        }

        if (updateChecker.canAutoInstall(updateInfo) &&
            updateInstall.status != AmpForgeUpdate::InstallStatus::Running &&
            updateInstall.status != AmpForgeUpdate::InstallStatus::Done &&
            hit(installX, btnW))
        {
            // startInstall() spawns the download/verify/replace worker and
            // returns immediately; uiIdle() picks up its progress.
            updateChecker.startInstall(updateInfo);
            updateInstall = updateChecker.lastInstall();
            updateInstallSeenRevision = updateInstall.revision;
            repaint();
            return;
        }

        if (hit(checkX, checkW))
        {
            if (updateInfo.status != AmpForgeUpdate::CheckStatus::Checking)
            {
                updateChecker.check(AmpForgeUpdate::Checker::currentVersion());
                updateInfo = updateChecker.info();
                updateSeenRevision = updateInfo.revision;
            }
            repaint();
        }
    }

    void handleModalClick(float mx, float my)
    {
        const float boxW = 360.0f, boxH = 150.0f;
        const float boxX = (viewWidth() - boxW) * 0.5f;
        const float boxY = (viewHeight() - boxH) * 0.5f;

        const float btnW = 100.0f, btnH = 34.0f;
        const float saveX = boxX + boxW - btnW - 18.0f;
        const float cancelX = saveX - btnW - 12.0f;
        const float btnY = boxY + boxH - btnH - 18.0f;

        // Clicking the text field now really focuses it (and selects the
        // pre-filled name) instead of the old behavior, where the whole
        // modal treated the field as inert and only Save/Cancel reacted.
        const float fieldX = boxX + 18.0f, fieldY = boxY + 48.0f;
        const float fieldW = boxW - 36.0f, fieldH = 34.0f;
        if (mx >= fieldX && mx <= fieldX + fieldW && my >= fieldY && my <= fieldY + fieldH)
        {
            presetNameSelectAll = !nameInputBuffer.empty();
            presetNameCaret = nameInputBuffer.size();
            presetNameCaretOn = true;
            presetNameCaretTimer = 0.0f;
        }
        else if (mx >= saveX && mx <= saveX + btnW && my >= btnY && my <= btnY + btnH)
        {
            confirmSavePreset();
        }
        else if (mx >= cancelX && mx <= cancelX + btnW && my >= btnY && my <= btnY + btnH)
        {
            savingPreset = false;
            presetNameSelectAll = false;
            nameInputBuffer.clear();
        }
        repaint();
    }

    // Looks up a knob's definition given the same (pedalIndex, knobIndex)
    // pair the drag/type-to-edit code already threads through everywhere -
    // this is the one place that also knows about kInputPedalIndex, so the
    // shared drag/edit code above doesn't need to.
    const KnobDef& resolveKnob(int pedalIndex, int knobIndex) const
    {
        if (pedalIndex == kInputPedalIndex)
            return kInputGainKnob;
        return kPedalDefs[pedalIndex].knobs[knobIndex];
    }

    // ---------------- Manual knob value entry ----------------

    void startKnobEdit(int pedalIndex, int knobIndex)
    {
        editingKnobPedal = pedalIndex;
        editingKnobIndex = knobIndex;

        const KnobDef& knob = resolveKnob(pedalIndex, knobIndex);
        float shown = paramValues[knob.paramIndex];
        if (knob.asPercent)
            shown *= 100.0f;

        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.*f", knob.asPercent ? 0 : knob.decimals, shown);
        knobEditBuffer = buf;
        knobEditFresh = true;
        repaint();
    }

    void confirmKnobEdit()
    {
        if (editingKnobPedal < 0)
            return;

        const KnobDef& knob = resolveKnob(editingKnobPedal, editingKnobIndex);
        if (!knobEditBuffer.empty() && knobEditBuffer != "-")
        {
            float typed = std::strtof(knobEditBuffer.c_str(), nullptr);
            if (knob.asPercent)
                typed *= 0.01f;
            typed = std::max(knob.minVal, std::min(knob.maxVal, typed));

            editParameter(knob.paramIndex, true);
            setParameterValue(knob.paramIndex, typed);
            paramValues[knob.paramIndex] = typed;
            displayValues[knob.paramIndex] = typed;
            editParameter(knob.paramIndex, false);
        }

        editingKnobPedal = -1;
        editingKnobIndex = -1;
        knobEditBuffer.clear();
        knobEditFresh = false;
        repaint();
    }

    void cancelKnobEdit()
    {
        editingKnobPedal = -1;
        editingKnobIndex = -1;
        knobEditBuffer.clear();
        knobEditFresh = false;
        repaint();
    }

    // Shared by every knob hit-test: a second click on the same knob within
    // kKnobDoubleClickMs opens its exact-value editor instead of starting
    // another drag (issue #4) - the same editor a click on the value chip
    // below the knob opens. Returns true when the editor was opened, so the
    // caller knows not to start a drag on this press too.
    bool knobDoubleClicked(int pedalIndex, int knobIndex)
    {
        const auto now = std::chrono::steady_clock::now();
        const bool doubleClick =
            lastKnobClickPedal == pedalIndex &&
            lastKnobClickIndex == knobIndex &&
            !knobDragMoved &&
            std::chrono::duration<double, std::milli>(now - lastKnobClickTime).count() <= kKnobDoubleClickMs;

        if (doubleClick)
        {
            lastKnobClickPedal = -1;
            lastKnobClickIndex = -1;
            startKnobEdit(pedalIndex, knobIndex);
            return true;
        }

        lastKnobClickPedal = pedalIndex;
        lastKnobClickIndex = knobIndex;
        lastKnobClickTime = now;
        knobDragMoved = false;
        return false;
    }

    // Starts a scrollbar drag if (mx, my) is on one of the two, returning
    // true when the press was consumed. 1 = the rack's bar, 2 = the
    // palette's (see draggingScrollbar).
    bool handleScrollbarPress(float mx, float my)
    {
        for (int which = 1; which <= 2; ++which)
        {
            const ScrollbarGeom g = (which == 1) ? rackScrollbarGeom() : paletteScrollbarGeom();
            if (!g.visible)
                continue;
            if (mx < g.x - kScrollbarGrabSlopX || mx > g.x + kScrollbarW + kScrollbarGrabSlopX)
                continue;
            if (my < g.trackY || my > g.trackY + g.trackH)
                continue;

            // Pressing the thumb grabs it where it was pressed; pressing
            // the empty track first jumps the thumb there (centred on the
            // cursor) and then keeps dragging it - so one click both pages
            // and grabs, which is what every other scrollbar does.
            scrollbarDragGrabOffset = (my >= g.thumbY && my <= g.thumbY + g.thumbH)
                                          ? my - g.thumbY
                                          : g.thumbH * 0.5f;
            draggingScrollbar = which;
            applyScrollbarDrag(my);
            return true;
        }

        return false;
    }

    void applyScrollbarDrag(float my)
    {
        if (draggingScrollbar == 0)
            return;

        const ScrollbarGeom g = (draggingScrollbar == 1) ? rackScrollbarGeom() : paletteScrollbarGeom();
        if (!g.visible)
        {
            draggingScrollbar = 0;
            return;
        }

        // Only trackY/trackH/thumbH/maxScroll are used here, none of which
        // depend on the current offset - so re-deriving the geometry from
        // the offset this very call is about to change is safe.
        const float travel = std::max(1.0f, g.trackH - g.thumbH);
        const float thumbY = std::max(g.trackY, std::min(g.trackY + travel, my - scrollbarDragGrabOffset));
        const float offset = -((thumbY - g.trackY) / travel) * g.maxScroll;

        if (draggingScrollbar == 1)
            scrollOffset = offset;
        else
            paletteScrollOffset = offset;
        repaint();
    }

    // ---------------- Pedal chain logic ----------------

    void togglePedalPresence(int pedalIndex)
    {
        const int onParam = kPedalDefs[pedalIndex].onParam;
        if (onParam < 0)
            return;

        const bool currentlyOn = paramValues[onParam] > 0.5f;

        if (currentlyOn)
        {
            // Start a fade-out; uiIdle() clears the parameter once the
            // animation finishes (see the moduleRemoving handling there).
            moduleRemoving[pedalIndex] = true;
        }
        else
        {
            editParameter(onParam, true);
            addPedalAtDefaultPosition(pedalIndex);
            editParameter(onParam, false);
        }

        repaint();
    }

    // Turns a pedal on and drops it into its canonical slot in the
    // recommended signal chain (PedalDef::defaultPosition), rather than
    // appending it after whatever happens to be on the board already -
    // that "append at the end" behavior was what made the order feel like
    // it got scrambled after a few add/remove cycles. The user can still
    // drag it anywhere afterward.
    void addPedalAtDefaultPosition(int pedalIndex)
    {
        // Where the cards are drawn before this one joins the chain, so the
        // ones pushed down by its insertion can glide there (see
        // shiftModuleOffsetsAfterReflow()). Captured before the On param
        // flips below, while this pedal is still absent from the rack.
        float oldY[kPedalDefCount];
        snapshotModuleVisualY(oldY);

        moduleRemoving[pedalIndex] = false;

        const int onParam = kPedalDefs[pedalIndex].onParam;
        setParameterValue(onParam, 1.0f);
        paramValues[onParam] = 1.0f;

        // Insert this pedal into the CURRENT active order at the rank its
        // defaultPosition (a fixed "recommended signal chain" constant -
        // see kPaletteRows's comment above) gives it among the pedals
        // already on, then reflow everyone to dense, unique position
        // values - the same scheme the live drag-and-drop reflow in
        // onMouse() uses. Just writing defaultPosition straight into this
        // pedal's Position param (the old behavior) could land it on the
        // exact same value an already-active pedal now occupies:
        // defaultPosition is a fixed 0-18 constant, but drag-and-drop
        // compacts active pedals into a dense 0..N-1 range, so once
        // that's happened, an untouched pedal's own default number often
        // falls right inside it. That tie is exactly what
        // EffectChain::rebuildOrder()'s std::sort (not a stable sort)
        // then broke arbitrarily - i.e. adding a pedal back after
        // reordering the rack could scramble the signal chain.
        std::vector<int> active;
        for (int i = 0; i < kPedalDefCount; ++i)
        {
            const int otherOnParam = kPedalDefs[i].onParam;
            if (i != pedalIndex && (otherOnParam < 0 || paramValues[otherOnParam] > 0.5f))
                active.push_back(i);
        }
        std::sort(active.begin(), active.end(), [this](int a, int b)
        {
            return paramValues[kPedalDefs[a].positionParam] < paramValues[kPedalDefs[b].positionParam];
        });

        size_t insertAt = active.size();
        for (size_t i = 0; i < active.size(); ++i)
        {
            if (kPedalDefs[pedalIndex].defaultPosition < kPedalDefs[active[i]].defaultPosition)
            {
                insertAt = i;
                break;
            }
        }
        active.insert(active.begin() + insertAt, pedalIndex);

        for (size_t i = 0; i < active.size(); ++i)
        {
            const int posParam = kPedalDefs[active[i]].positionParam;
            const float newPos = static_cast<float>(i);
            if (paramValues[posParam] != newPos)
            {
                editParameter(posParam, true);
                setParameterValue(posParam, newPos);
                paramValues[posParam] = newPos;
                editParameter(posParam, false);
            }
        }

        // Cards that were pushed to a later slot glide out of the way; the
        // new pedal itself starts at its own slot and just fades/slides in
        // (oldY[pedalIndex] is kNoVisualY, so it is left untouched).
        shiftModuleOffsetsAfterReflow(oldY, -1);
        moduleAnimOffset[pedalIndex] = 0.0f;
        if (settlingModuleIndex == pedalIndex)
            settlingModuleIndex = -1;
        moduleAlpha[pedalIndex] = 0.0f; // animate it fading/sliding in
    }

    void swapPositions(int pedalA, int pedalB)
    {
        const int posParamA = kPedalDefs[pedalA].positionParam;
        const int posParamB = kPedalDefs[pedalB].positionParam;
        const float posA = paramValues[posParamA];
        const float posB = paramValues[posParamB];

        // See the drag-reflow loop's comment above for why these need an
        // editParameter() bracket, same as every other parameter write in
        // this file - a setParameterValue() sent outside a begin/end-edit
        // gesture is what let two pedals end up sharing one Position value
        // on the DSP side, which EffectChain::rebuildOrder()'s std::sort
        // then breaks ties on arbitrarily.
        editParameter(posParamA, true);
        setParameterValue(posParamA, posB);
        editParameter(posParamA, false);
        editParameter(posParamB, true);
        setParameterValue(posParamB, posA);
        editParameter(posParamB, false);
        paramValues[posParamA] = posB;
        paramValues[posParamB] = posA;
        displayValues[posParamA] = posB;
        displayValues[posParamB] = posA;
    }

    // Called when the mouse is released while a palette drag was active.
    void finishPaletteDrag(float mx, float my)
    {
        const int pedalIndex = paletteDraggingPedal;
        paletteDraggingPedal = -1;

        if (!paletteDragMoved)
        {
            // Just a click, no real drag - keep the old quick add/remove behavior.
            togglePedalPresence(pedalIndex);
            return;
        }

        const bool alreadyOn = paramValues[kPedalDefs[pedalIndex].onParam] > 0.5f;
        if (alreadyOn)
            return; // dragging an already-active pedal is a no-op for now

        if (mx < kModuleLeft)
            return; // dropped outside the rack - cancel

        editParameter(kPedalDefs[pedalIndex].onParam, true);
        addPedalAtDefaultPosition(pedalIndex);
        editParameter(kPedalDefs[pedalIndex].onParam, false);

        // If dropped over a specific module, move the new pedal there
        // instead of leaving it appended at the very end.
        const std::vector<int> order = getActiveOrder();
        float y = kPedalRackTop + scrollOffset;
        for (int p : order)
        {
            const float moduleH = kPedalCardH;
            if (p != pedalIndex && my >= y && my < y + moduleH)
            {
                float oldY[kPedalDefCount];
                snapshotModuleVisualY(oldY);
                swapPositions(pedalIndex, p);
                // The dropped-in card starts at the target slot while fading
                // in; the card it displaced glides down from where it was.
                shiftModuleOffsetsAfterReflow(oldY, pedalIndex);
                break;
            }
            y += moduleH + kModuleGap;
        }
    }

    // ---------------- Card drag-reorder layout bookkeeping ----------------
    //
    // Reordering is FLIP-style: the chain layout is always the live, dense
    // Position-param order, and every card additionally carries
    // moduleAnimOffset - the leftover pixel distance between where it is
    // currently drawn and where its layout slot says it should be. When a
    // reorder changes slots, the displaced cards keep their old visual Y by
    // taking the delta as offset (so nothing teleports on screen), and
    // uiIdle() eases every offset back to zero so they glide into place.
    // Only the card under the cursor follows the pointer directly.

    // Current drawn top-Y of every active card (kNoVisualY when off-rack).
    void snapshotModuleVisualY(float outY[kPedalDefCount]) const
    {
        for (int i = 0; i < kPedalDefCount; ++i)
            outY[i] = kNoVisualY;
        const std::vector<int> order = getActiveOrder();
        const float baseY = kPedalRackTop + scrollOffset;
        const float stride = kPedalCardH + kModuleGap;
        for (size_t slot = 0; slot < order.size(); ++slot)
        {
            const int p = order[slot];
            outY[p] = baseY + static_cast<float>(slot) * stride + moduleAnimOffset[p];
        }
    }

    // Called right after position params changed to a new order: re-anchors
    // every card that existed before (oldY[p] != kNoVisualY) at its old
    // visual Y by absorbing the slot delta into moduleAnimOffset. skipPedal
    // is left alone for the card that is following the cursor or fading in
    // at its own fresh slot. Calling this again while an earlier glide is
    // still in flight is fine - the new delta stacks on whatever offset is
    // left, so rapid swaps during one drag stay continuous.
    void shiftModuleOffsetsAfterReflow(const float oldY[kPedalDefCount], int skipPedal)
    {
        const std::vector<int> order = getActiveOrder();
        const float baseY = kPedalRackTop + scrollOffset;
        const float stride = kPedalCardH + kModuleGap;
        for (size_t slot = 0; slot < order.size(); ++slot)
        {
            const int p = order[slot];
            if (p == skipPedal || oldY[p] == kNoVisualY)
                continue;
            moduleAnimOffset[p] = oldY[p] - (baseY + static_cast<float>(slot) * stride);
        }
    }

    // The press has travelled past kDragThreshold: lift the armed card and
    // open its Position edit gesture. Nothing in the rack moves yet - the
    // card takes its floating Y from the pointer delta so there is no jump
    // at the moment the drag activates, and its layout slot stays reserved
    // as the landing well (drawRack() skips drawing it there but keeps the
    // slot in the stack, so the cards above/below it don't close up).
    void beginModuleDrag(float my)
    {
        const int pedalIndex = pendingModuleDragIndex;
        pendingModuleDragIndex = -1;
        if (pedalIndex < 0)
            return;

        draggingModuleIndex = pedalIndex;
        dragModuleGrabOffsetY = pendingModuleDragStartY - pendingModuleDragCardStartY;
        dragModuleCurrentY = my - dragModuleGrabOffsetY;
        // The landing well sits at the true layout slot, independent of any
        // leftover settle offset this card might still have had.
        moduleAnimOffset[pedalIndex] = 0.0f;
        if (settlingModuleIndex == pedalIndex)
            settlingModuleIndex = -1;
        editParameter(kPedalDefs[pedalIndex].positionParam, true);
    }

    // Live reorder while a card is held: move it only to the slot whose
    // centre the card's centre is nearest to. Because a slot is reserved for
    // the held card the moment a drag starts, the initial target equals its
    // current slot and nothing shifts for a small wiggle - the rack reflows
    // only once the card really crosses a neighbour's centre, and then those
    // neighbours glide via moduleAnimOffset instead of jumping.
    void updateModuleDragTarget()
    {
        const int pedalIndex = draggingModuleIndex;
        if (pedalIndex < 0)
            return;

        std::vector<int> order = getActiveOrder();
        const int count = static_cast<int>(order.size());
        int currentSlot = -1;
        for (int i = 0; i < count; ++i)
        {
            if (order[static_cast<std::size_t>(i)] == pedalIndex)
                currentSlot = i;
        }
        if (count < 2 || currentSlot < 0)
            return;

        const float baseY = kPedalRackTop + scrollOffset;
        const float stride = kPedalCardH + kModuleGap;
        const float draggedCenterY = dragModuleCurrentY + kPedalCardH * 0.5f;
        const float nearestSlot = (draggedCenterY - (baseY + kPedalCardH * 0.5f)) / stride;
        int targetSlot = static_cast<int>(std::lround(nearestSlot));
        targetSlot = std::max(0, std::min(count - 1, targetSlot));
        if (targetSlot == currentSlot)
            return;

        // Capture where every card is drawn before the swap so the cards
        // that get displaced glide from their old positions.
        float oldY[kPedalDefCount];
        snapshotModuleVisualY(oldY);

        order.erase(order.begin() + currentSlot);
        order.insert(order.begin() + targetSlot, pedalIndex);

        for (int slot = 0; slot < count; ++slot)
        {
            const int p = order[static_cast<std::size_t>(slot)];
            const int posParam = kPedalDefs[p].positionParam;
            const float newPos = static_cast<float>(slot);
            if (paramValues[posParam] == newPos)
                continue;
            // The dragged pedal's own Position param already has an open
            // edit gesture (beginModuleDrag() opened it, finishModuleDrag()
            // closes it). Every OTHER pedal reflowed out of the way is an
            // instant one-shot write and must be bracketed with its own
            // editParameter() pair: sending setParameterValue() outside a
            // begin/end-edit gesture can be dropped or reordered by hosts,
            // and under a fast drag that left two pedals sharing one
            // Position value on the DSP side - EffectChain::rebuildOrder()'s
            // std::sort (not stable) then broke the tie arbitrarily, i.e.
            // "reordering pedals scrambles the signal chain".
            if (p != pedalIndex)
                editParameter(posParam, true);
            setParameterValue(posParam, newPos);
            paramValues[posParam] = newPos;
            if (p != pedalIndex)
                editParameter(posParam, false);
        }

        shiftModuleOffsetsAfterReflow(oldY, pedalIndex);
    }

    // Released: close the Position edit gesture and hand the card's floating
    // Y over to moduleAnimOffset (relative to its new layout slot), so it
    // glides into the landing well instead of snapping there. uiIdle() eases
    // that offset to zero and clears the lifted-shadow state.
    void finishModuleDrag()
    {
        if (draggingModuleIndex < 0)
            return;
        const int pedalIndex = draggingModuleIndex;
        draggingModuleIndex = -1;
        editParameter(kPedalDefs[pedalIndex].positionParam, false);

        const std::vector<int> order = getActiveOrder();
        const float baseY = kPedalRackTop + scrollOffset;
        const float stride = kPedalCardH + kModuleGap;
        float targetY = dragModuleCurrentY;
        for (size_t slot = 0; slot < order.size(); ++slot)
        {
            if (order[slot] == pedalIndex)
            {
                targetY = baseY + static_cast<float>(slot) * stride;
                break;
            }
        }
        moduleAnimOffset[pedalIndex] = dragModuleCurrentY - targetY;
        if (std::fabs(moduleAnimOffset[pedalIndex]) <= 0.05f)
        {
            moduleAnimOffset[pedalIndex] = 0.0f;
            settlingModuleIndex = -1;
        }
        else
        {
            settlingModuleIndex = pedalIndex;
        }
    }

    std::vector<int> getActiveOrder() const
    {
        std::vector<int> active;
        for (int i = 0; i < kPedalDefCount; ++i)
        {
            const int onParam = kPedalDefs[i].onParam;
            if (onParam < 0 || paramValues[onParam] > 0.5f)
                active.push_back(i);
        }
        std::sort(active.begin(), active.end(), [this](int a, int b)
        {
            return paramValues[kPedalDefs[a].positionParam] < paramValues[kPedalDefs[b].positionParam];
        });
        return active;
    }

    // The pedal rack's width, given the window's current width - shared by
    // the paint code (drawRack()) and the hit-testing code (onMouse()) so
    // they can't drift apart the way two copies of this formula once did.
    static float rackModuleWidth(float width)
    {
        return width - kModuleLeft - kSidebarWidth - kSidebarGap - 20.0f;
    }

    float totalContentHeight() const
    {
        const std::vector<int> order = getActiveOrder();
        const float moduleH = kPedalCardH;
        if (order.empty())
            return 0.0f;
        return static_cast<float>(order.size()) * moduleH + static_cast<float>(order.size() - 1) * kModuleGap;
    }

    // Same idea as totalContentHeight() above, for the palette's own row
    // list - kPaletteRows already carries each row's absolute y/height
    // (see its own comment for why), so the total is just the last row's
    // bottom edge relative to where the list starts.
    static float paletteContentHeight()
    {
        if (kPaletteRows.empty())
            return 0.0f;
        const PaletteRow& last = kPaletteRows.back();
        return (last.y + last.height) - kRackTop;
    }

    // Geometry of one of the two scrollbars (the rack's and the palette
    // list's). Kept in one place so the drawing code and the drag
    // hit-test in onMouse()/onMotion() can't drift apart - issue #3 was
    // exactly that: the bars were drawn, but nothing handled clicks on
    // them, so they were pure decoration on a window short enough to need
    // them.
    struct ScrollbarGeom
    {
        bool  visible   = false;
        float x         = 0.0f;
        float trackY    = 0.0f;
        float trackH    = 0.0f;
        float thumbY    = 0.0f;
        float thumbH    = 0.0f;
        float maxScroll = 0.0f; // content height minus visible height, in px
    };

    static ScrollbarGeom makeScrollbarGeom(float x, float trackY, float visibleH,
                                           float contentH, float offset, float minThumbH)
    {
        ScrollbarGeom g;
        if (visibleH <= 0.0f || contentH <= visibleH)
            return g;

        g.visible   = true;
        g.x         = x;
        g.trackY    = trackY;
        g.trackH    = visibleH - 10.0f;
        g.thumbH    = std::max(minThumbH, g.trackH * (visibleH / contentH));
        g.maxScroll = contentH - visibleH;

        const float frac = std::max(0.0f, std::min(1.0f, (-offset) / std::max(1.0f, g.maxScroll)));
        g.thumbY = g.trackY + frac * (g.trackH - g.thumbH);
        return g;
    }

    ScrollbarGeom rackScrollbarGeom() const
    {
        // Hugs the rack's own right edge (within the gap before the status
        // sidebar), not the window edge - see drawRack()'s comment.
        const float moduleW = rackModuleWidth(viewWidth());
        return makeScrollbarGeom(kModuleLeft + moduleW + 6.0f, kPedalRackTop + 5.0f,
                                 viewHeight() - kPedalRackTop,
                                 totalContentHeight(), scrollOffset, 30.0f);
    }

    ScrollbarGeom paletteScrollbarGeom() const
    {
        return makeScrollbarGeom(kPaletteWidth - 8.0f, kRackTop + 5.0f,
                                 viewHeight() - kRackTop - kPaletteFooterH,
                                 paletteContentHeight(), paletteScrollOffset, 24.0f);
    }

    // ---------------- Tuner ----------------

    struct NoteInfo
    {
        const char* name;
        int octave;
        float cents; // -50..+50, distance from this note's exact pitch
    };

    // Standard equal-temperament conversion: how many semitones (possibly
    // fractional) hz is from A4 (440Hz, MIDI note 69) says both which
    // note is closest and how far off it is - the fractional remainder,
    // in cents (1/100 semitone), is exactly what the tuner needle shows.
    static NoteInfo frequencyToNote(float hz)
    {
        const float midiFloat = 69.0f + 12.0f * std::log2(hz / 440.0f);
        const int midiRounded = static_cast<int>(std::round(midiFloat));
        const float cents = (midiFloat - static_cast<float>(midiRounded)) * 100.0f;
        const int noteIndex = ((midiRounded % 12) + 12) % 12;
        const int octave = midiRounded / 12 - 1; // MIDI note 0 = C-1, so note 60 (C4) needs -1 here
        return { kNoteNames[noteIndex], octave, cents };
    }

    void openTuner()
    {
        editParameter(kParamTunerOn, true);
        setParameterValue(kParamTunerOn, 1.0f);
        paramValues[kParamTunerOn] = 1.0f;
        editParameter(kParamTunerOn, false);
        repaint();
    }

    void closeTuner()
    {
        editParameter(kParamTunerOn, true);
        setParameterValue(kParamTunerOn, 0.0f);
        paramValues[kParamTunerOn] = 0.0f;
        editParameter(kParamTunerOn, false);
        repaint();
    }

    void formatKnobValue(const KnobDef& knob, float value, char* buf, size_t bufSize) const
    {
        if (knob.isSyncDivision)
        {
            const int idx = std::clamp(static_cast<int>(std::round(value)), 0, kSyncDivisionCount - 1);
            std::snprintf(buf, bufSize, "%s", kSyncDivisions[idx].label);
        }
        else if (knob.isAmpType)
        {
            const int idx = std::clamp(static_cast<int>(std::round(value)), 0, ampforge::kAmpVoicingCount - 1);
            std::snprintf(buf, bufSize, "%s", ampforge::kAmpVoicings[idx].name);
        }
        else if (knob.isAutotuneScale)
        {
            const int idx = std::clamp(static_cast<int>(std::round(value)), 0, ampforge::kScaleCount - 1);
            std::snprintf(buf, bufSize, "%s", ampforge::kScales[idx].name);
        }
        else if (knob.isAutotuneKey)
        {
            const int idx = std::clamp(static_cast<int>(std::round(value)), 0, 11);
            std::snprintf(buf, bufSize, "%s", kNoteNames[idx]);
        }
        else if (knob.asPercent)
            std::snprintf(buf, bufSize, "%.0f%%", value * 100.0f);
        else
            std::snprintf(buf, bufSize, "%.*f%s", knob.decimals, value, knob.unit);
    }

    // ---------------- Drawing ----------------

    // Vertical gradient used by every "button-like" rectangle so the whole
    // UI reads as one consistent, slightly glossy material.
    Paint buttonGradient(float x, float y, float h, bool active)
    {
        return active
            ? linearGradient(x, y, x, y + h, Color(kColorButtonAccent, Color(255, 255, 255), 0.25f), kColorButtonAccent)
            : linearGradient(x, y, x, y + h, Color(kColorButton, Color(255, 255, 255), 0.07f), Color(kColorButton, Color(0, 0, 0), 0.15f));
    }

    void drawButton(float x, float y, float w, float h, const char* label, bool active, float alpha = 1.0f)
    {
        save();
        globalAlpha(alpha);

        beginPath();
        roundedRect(x, y, w, h, 6.0f);
        fillPaint(buttonGradient(x, y, h, active));
        fill();
        closePath();
        beginPath();
        roundedRect(x, y, w, h, 6.0f);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, active ? 0.18f : 0.06f));
        stroke();
        closePath();

        fontSize(13.0f);
        fillColor(active ? kColorTextDark : kColorTextPrimary);
        textAlign(ALIGN_CENTER | ALIGN_MIDDLE);
        text(x + w * 0.5f, y + h * 0.5f, label, nullptr);

        restore();
    }

    // The AmpForge mark: a forged-steel tile lit from below by furnace glow,
    // with a white-hot electric guitar neck being forged on a steel anvil.
    // The guitar says what the app is for; the anvil, quench-dark steel and
    // flying furnace sparks say "forge" (metalwork, not a cute music icon).
    // The previous upright guitar-on-blue tile read as a butterfly-like
    // silhouette with a sparkle at 30px, so this mark leans on shapes that
    // stay unambiguous when tiny: the bright tapered horn, pinched waist and
    // flared foot of the anvil, plus the hot diagonal bar of the neck. Drawn
    // as plain NanoVG shapes on a 30x30 grid (`s = size / 30`), so the top bar
    // uses it at 1:1 and larger placements scale cleanly; docs/logo.svg
    // mirrors these exact shapes and coordinates so the two never drift.
    void drawLogoMark(float x, float y, float size)
    {
        const float s = size / 30.0f;

        // Soft warm furnace glow behind the tile so it lifts off the dark top
        // bar (this is a glow, not a sparkle - no star shapes anywhere).
        beginPath();
        rect(x - 6.0f * s, y - 4.0f * s, size + 12.0f * s, size + 14.0f * s);
        fillPaint(boxGradient(x, y + 2.0f * s, size, size, 7.0f * s, 11.0f * s,
                              Color(255, 138, 42, 0.32f), Color(255, 138, 42, 0.0f)));
        fill();
        closePath();

        // Tile: dark forged steel, then a radial ember glow rising from the
        // bottom edge as if the anvil sat in front of an open furnace.
        beginPath();
        roundedRect(x, y, size, size, 8.0f * s);
        fillPaint(linearGradient(x, y, x + size, y + size,
                                  Color(74, 88, 112), Color(11, 14, 20)));
        fill();
        closePath();
        beginPath();
        roundedRect(x, y, size, size, 8.0f * s);
        fillPaint(radialGradient(x + 15.0f * s, y + 27.6f * s, 0.0f, 23.4f * s,
                                  Color(255, 170, 63, 0.66f), Color(255, 74, 18, 0.0f)));
        fill();
        closePath();
        // Hairline rim: cool steel top edge, warm glow at the foot.
        beginPath();
        roundedRect(x, y, size, size, 8.0f * s);
        strokeWidth(0.8f * s);
        strokeColor(Color(236, 242, 255, 0.30f));
        stroke();
        closePath();

        // Glowing guitar neck rising out of the anvil (drawn first so the
        // anvil overlaps its buried base). The whole group is translated to
        // the anvil's top face, leaned 19 degrees right and scaled 0.8; local
        // coordinates run y-down, with the neck along x=0 and the swept
        // 6-in-line headstock at negative y.
        save();
        translate(x + 14.7f * s, y + 18.9f * s);
        rotate(0.33161256f); // 19 degrees
        scale(0.8f * s, 0.8f * s);

        // Halo: NanoVG has no blur filter, so the bloom around the hot metal
        // is faked with translucent orange copies behind the neck and
        // headstock. The headstock outline is repeated below for the crisp
        // fill too.
        beginPath();
        roundedRect(-1.05f, -14.1f, 2.1f, 15.0f, 0.45f);
        strokeWidth(2.8f);
        strokeColor(Color(255, 138, 31, 0.20f));
        stroke();
        closePath();
        beginPath();
        moveTo(-1.05f, -13.4f);
        lineTo(-2.0f, -13.95f);
        bezierTo(-2.35f, -14.95f, -2.1f, -16.25f, -1.3f, -17.15f);
        bezierTo(-0.55f, -17.95f, 0.55f, -18.25f, 1.6f, -17.95f);
        bezierTo(2.8f, -17.6f, 3.95f, -16.95f, 4.15f, -16.05f);
        bezierTo(4.3f, -15.3f, 3.6f, -14.75f, 2.55f, -14.5f);
        bezierTo(1.85f, -14.33f, 1.35f, -13.88f, 0.85f, -13.4f);
        closePath();
        fillColor(Color(255, 138, 31, 0.24f));
        fill();
        strokeWidth(1.6f);
        strokeColor(Color(255, 138, 31, 0.18f));
        stroke();
        closePath();

        // The hot metal gradient runs white-yellow at the buried base of the
        // neck (closest to the forge) through amber to orange at the tip.
        const Paint hotMetal = linearGradient(0.0f, 0.9f, 0.0f, -18.25f,
                                              Color(255, 243, 196), Color(255, 106, 26));

        // Neck bar.
        beginPath();
        roundedRect(-1.05f, -14.1f, 2.1f, 15.0f, 0.45f);
        fillPaint(hotMetal);
        fill();
        closePath();

        // Headstock: the slim, asymmetric 6-in-line paddle of a Strat-style
        // electric guitar, sweeping out to the right of the neck and curling
        // back at the tip. Wider than the neck so it reads as a guitar part
        // and not a match head at 30px.
        beginPath();
        moveTo(-1.05f, -13.4f);
        lineTo(-2.0f, -13.95f);
        bezierTo(-2.35f, -14.95f, -2.1f, -16.25f, -1.3f, -17.15f);
        bezierTo(-0.55f, -17.95f, 0.55f, -18.25f, 1.6f, -17.95f);
        bezierTo(2.8f, -17.6f, 3.95f, -16.95f, 4.15f, -16.05f);
        bezierTo(4.3f, -15.3f, 3.6f, -14.75f, 2.55f, -14.5f);
        bezierTo(1.85f, -14.33f, 1.35f, -13.88f, 0.85f, -13.4f);
        closePath();
        fillPaint(hotMetal);
        fill();
        closePath();

        // Three tuning-peg studs along the headstock's outer edge and five
        // fret lines across the neck - the details that make the glowing bar
        // unmistakably a guitar neck even at small sizes.
        const float pegPos[3][2] = {{0.1f, -16.9f}, {1.35f, -17.25f}, {2.7f, -16.75f}};
        for (const auto& peg : pegPos)
        {
            beginPath();
            circle(peg[0], peg[1], 0.42f);
            fillColor(Color(90, 37, 8, 0.90f));
            fill();
            closePath();
        }
        for (float fretY : {-12.2f, -9.9f, -7.6f, -5.3f, -3.0f})
        {
            beginPath();
            rect(-1.05f, fretY, 2.1f, 0.42f);
            fillColor(Color(58, 28, 8, 0.86f));
            fill();
            closePath();
        }
        restore();

        // The anvil: bright steel top with a long left horn, heel step at the
        // right, arched waist and flared base. Drawn after the neck so the
        // hot base disappears into the anvil face.
        save();
        translate(x + 0.35f * s, y + 0.15f * s);
        scale(s, s);
        beginPath();
        moveTo(2.0f, 18.5f);
        bezierTo(3.0f, 17.75f, 4.6f, 17.45f, 6.6f, 17.45f);
        lineTo(23.6f, 17.45f);
        bezierTo(25.0f, 17.45f, 25.9f, 18.05f, 25.9f, 18.85f);
        bezierTo(25.9f, 19.6f, 25.2f, 20.05f, 24.0f, 20.05f);
        lineTo(21.3f, 20.05f);
        bezierTo(19.9f, 20.2f, 19.35f, 20.95f, 19.35f, 21.95f);
        bezierTo(19.35f, 22.95f, 20.1f, 23.4f, 22.2f, 23.75f);
        lineTo(23.8f, 23.98f);
        bezierTo(25.0f, 24.16f, 25.65f, 24.85f, 25.65f, 25.68f);
        bezierTo(25.65f, 26.55f, 25.05f, 27.08f, 24.05f, 27.08f);
        lineTo(7.45f, 27.08f);
        bezierTo(6.55f, 27.08f, 5.98f, 26.58f, 5.98f, 25.74f);
        bezierTo(5.98f, 24.9f, 6.6f, 24.22f, 7.85f, 24.02f);
        lineTo(9.6f, 23.75f);
        bezierTo(11.65f, 23.4f, 12.4f, 22.95f, 12.4f, 21.95f);
        bezierTo(12.4f, 20.95f, 11.85f, 20.2f, 10.45f, 20.05f);
        lineTo(7.0f, 19.72f);
        bezierTo(4.7f, 19.5f, 2.25f, 19.25f, 2.0f, 18.5f);
        closePath();
        fillPaint(linearGradient(0.0f, 17.45f, 0.0f, 27.08f,
                                  Color(246, 249, 255), Color(79, 92, 116)));
        fill();
        closePath();

        // Warm bounce light on the anvil's top face under the hot neck, so
        // the metal looks lit by the forge rather than pasted on top of it.
        save();
        translate(14.6f, 18.05f);
        scale(1.0f, 0.72f / 4.4f);
        beginPath();
        circle(0.0f, 0.0f, 4.4f);
        fillPaint(radialGradient(0.0f, 0.0f, 0.0f, 4.4f,
                                  Color(255, 178, 70, 0.72f), Color(255, 154, 46, 0.0f)));
        fill();
        closePath();
        restore();
        restore();

        // Flying furnace sparks: a tight burst of molten embers thrown off the
        // point where the hot neck bites the anvil face. The first version drew
        // four round-capped sticks fanned out over the empty tile, which read as
        // detached orange ticks the larger the mark was drawn - a spark is not a
        // bar, it is a bright molten head dragging a short cooling trail behind
        // it. So every ember below is a thin tail behind a glowing head, all of
        // them radiating from that one contact point, shrinking and cooling
        // (white-yellow -> amber -> dim orange) as they fly away.
        //
        // {tailX, tailY, headX, headY, tailWidth, headRadius, molten core}, on
        // the same 30x30 grid the rest of the mark uses.
        struct Ember
        {
            float tailX, tailY, headX, headY, tailWidth, headRadius;
            Color core;
        };
        const Ember embers[] = {
            {14.70f, 16.75f, 13.85f, 16.05f, 0.15f, 0.155f, Color(255, 246, 216)},
            {14.30f, 17.05f, 13.25f, 16.55f, 0.13f, 0.130f, Color(255, 240, 196)},
            {15.15f, 16.35f, 14.75f, 15.35f, 0.13f, 0.140f, Color(255, 246, 216)},
            {14.40f, 16.15f, 13.55f, 15.35f, 0.11f, 0.105f, Color(255, 233, 168)},
            {13.70f, 16.60f, 12.75f, 15.85f, 0.10f, 0.095f, Color(255, 223, 156)},
            {15.60f, 16.90f, 16.05f, 16.15f, 0.10f, 0.095f, Color(255, 223, 156)},
            {13.35f, 15.90f, 12.45f, 15.05f, 0.08f, 0.080f, Color(255, 214, 142)},
            {15.25f, 15.50f, 15.00f, 14.55f, 0.08f, 0.080f, Color(255, 214, 142)},
            {15.85f, 17.00f, 16.60f, 16.60f, 0.07f, 0.070f, Color(255, 202, 126)},
        };

        // Trails first, so the glowing heads drawn below sit on top of their
        // blunt ends instead of showing a seam.
        lineCap(ROUND);
        for (const auto& ember : embers)
        {
            beginPath();
            moveTo(x + ember.tailX * s, y + ember.tailY * s);
            lineTo(x + ember.headX * s, y + ember.headY * s);
            strokeWidth(ember.tailWidth * s);
            strokeColor(Color(255, 154, 46, 0.55f));
            stroke();
            closePath();
        }
        lineCap(BUTT);

        // Then the heads: a soft bloom with the white-hot core on top. NanoVG
        // has no blur filter, so the bloom is a radial gradient fading out at
        // twice the core radius - the same trick the neck's halo uses above.
        for (const auto& ember : embers)
        {
            const float headX = x + ember.headX * s, headY = y + ember.headY * s;
            const float bloom = ember.headRadius * 2.0f * s;
            beginPath();
            circle(headX, headY, bloom);
            fillPaint(radialGradient(headX, headY, 0.0f, bloom,
                                     Color(255, 179, 71, 0.95f), Color(255, 138, 31, 0.0f)));
            fill();
            closePath();
            beginPath();
            circle(headX, headY, ember.headRadius * s);
            fillColor(ember.core);
            fill();
            closePath();
        }

        // The strike itself: the neck's hot base sinks into the face and lights
        // it. Without this the burst reads as decoration floating next to the
        // neck rather than as something the neck is throwing off.
        beginPath();
        ellipse(x + 15.35f * s, y + 17.35f * s, 0.95f * s, 0.33f * s);
        fillPaint(radialGradient(x + 15.35f * s, y + 17.35f * s, 0.0f, 0.95f * s,
                                 Color(255, 178, 70, 0.50f), Color(255, 138, 31, 0.0f)));
        fill();
        closePath();
        beginPath();
        ellipse(x + 15.35f * s, y + 17.32f * s, 0.30f * s, 0.13f * s);
        fillColor(Color(255, 246, 216, 0.85f));
        fill();
        closePath();
    }

    void drawTopBar(float width)
    {
        beginPath();
        rect(0.0f, 0.0f, width, kTopBarHeight);
        fillPaint(linearGradient(0.0f, 0.0f, 0.0f, kTopBarHeight, Color(36, 36, 43), Color(19, 19, 23)));
        fill();
        closePath();

        // A hairline accent gradient under the top bar (blue on the left,
        // fading through indigo) with a restrained glow - separates chrome
        // from content without the old full-width bright blue stripe.
        beginPath();
        rect(0.0f, kTopBarHeight - 1.5f, width, 1.5f);
        fillPaint(linearGradient(0.0f, 0.0f, width, 0.0f,
                                  kColorButtonAccent.withAlpha(0.78f),
                                  Color(120, 100, 245, 0.26f)));
        fill();
        closePath();
        beginPath();
        rect(0.0f, kTopBarHeight - 1.5f, width, 12.0f);
        fillPaint(boxGradient(0.0f, kTopBarHeight - 1.5f, width, 2.0f, 0.0f, 9.0f,
                               kColorButtonAccent.withAlpha(0.16f), kColorButtonAccent.withAlpha(0.0f)));
        fill();
        closePath();

        const float logoSize = 30.0f, logoX = 15.0f, logoY = (kTopBarHeight - logoSize) * 0.5f;
        drawLogoMark(logoX, logoY, logoSize);

        // Two-tone wordmark: "Amp" in near-white, "Forge" in hot amber -
        // the same molten-metal hue as the glowing neck in the mark, which
        // ties the name to the forge theme instead of the old blue. Each
        // half is stamped twice with a sub-pixel offset so the single-weight
        // UI font reads as semibold without needing a second font face
        // bundled just for the brand. "Amp" is measured so the split lands at
        // the same spot on every font backend.
        fontSize(19.0f);
        textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
        textLetterSpacing(0.4f);
        DGL_NAMESPACE::Rectangle<float> ampBounds;
        const float ampW = textBounds(0.0f, 0.0f, "Amp", nullptr, ampBounds);
        const float wordX = logoX + logoSize + 11.0f;
        const float wordY = kTopBarHeight * 0.5f;
        fillColor(Color(240, 243, 250));
        text(wordX, wordY, "Amp", nullptr);
        text(wordX + 0.5f, wordY, "Amp", nullptr);
        fillColor(Color(255, 180, 84));
        const float forgeX = wordX + ampW + 0.4f;
        text(forgeX, wordY, "Forge", nullptr);
        text(forgeX + 0.5f, wordY, "Forge", nullptr);
        textLetterSpacing(0.0f);

        // Standalone only: the audio settings panel used to be invisible -
        // the only way to change latency/device was to configure JACK /
        // PipeWire by hand before launching. A plain "Settings" button in
        // the same place every other app puts one fixes that discoverability
        // problem without adding any UI to the plugin builds (where the
        // host itself owns the audio device).
        if (standaloneAudioAvailable)
        {
            float settingsX = 0.0f, settingsY = 0.0f;
            getAudioSettingsButtonRect(width, settingsX, settingsY, standaloneApp);
            drawButton(settingsX, settingsY, kAudioSettingsButtonW, kAudioSettingsButtonH,
                       "Settings", audioSettingsOpen);
        }

        // Standalone only: package managers/installers handle plugin updates,
        // but the portable standalone executable has no such channel. This
        // button lights up (active style) as soon as a newer GitHub release
        // is found, which is the whole "notification" part of the update
        // model - it never changes any file by itself.
        if (standaloneApp)
        {
            float updateX = 0.0f, updateY = 0.0f;
            getUpdateButtonRect(width, updateX, updateY);
            drawButton(updateX, updateY, kUpdateButtonW, kUpdateButtonH, "Updates",
                       updateDialogOpen || updateInfo.status == AmpForgeUpdate::CheckStatus::Available);
        }

        drawCpuMeter(width - 20.0f, kTopBarHeight * 0.5f, displayValues[kParamCpuLoad]);
    }

    // A small "CPU xx%" readout with a status dot, right-aligned in the
    // top bar - especially useful since the Cabinet block's convolution
    // can be the single most expensive thing in the chain. Green/amber/red
    // thresholds are a rough, deliberately generous heuristic (a plugin
    // sitting at 50% of one block's budget is already worth noticing, not
    // just the point right before an actual dropout).
    void drawCpuMeter(float rightX, float centerY, float load)
    {
        const Color dotColor = (load > 0.85f) ? kColorRemove
                              : (load > 0.5f)  ? Color(230, 175, 60)
                                                : kColorOn;

        // Fixed-width layout (dot, then "CPU xx%" text) rather than
        // measuring the text and working backwards from rightX - simpler,
        // and immune to font-metric differences between platforms.
        const float dotX = rightX - 66.0f;
        const float textX = dotX + 10.0f;

        beginPath();
        circle(dotX, centerY, 4.0f);
        fillColor(dotColor);
        fill();
        closePath();

        char buf[16];
        std::snprintf(buf, sizeof(buf), "CPU %.0f%%", load * 100.0f);

        fontSize(12.0f);
        fillColor(kColorTextMuted);
        textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
        text(textX, centerY, buf, nullptr);
    }

    void drawControlBar()
    {
        const float width = viewWidth();

        beginPath();
        rect(0.0f, kTopBarHeight, width, kControlBarHeight);
        fillPaint(linearGradient(0.0f, kTopBarHeight, 0.0f, kTopBarHeight + kControlBarHeight, Color(26, 26, 32), Color(19, 19, 23)));
        fill();
        closePath();
        beginPath();
        rect(0.0f, kTopBarHeight + kControlBarHeight - 1.0f, width, 1.0f);
        fillColor(Color(0, 0, 0, 0.4f));
        fill();
        closePath();

        const float presetBtnW = 220.0f;
        const float newBtnW = 70.0f;
        const float saveBtnW = 70.0f;
        const float deleteBtnW = 70.0f;
        const float tunerBtnW = 70.0f;
        const float abBtnW = 32.0f;
        const float exportBtnW = 70.0f;
        const float importBtnW = 70.0f;
        const float gap = 8.0f;
        const float btnY = kTopBarHeight + 6.0f;
        const float btnH = kControlBarHeight - 12.0f;
        float x = 12.0f;

        // Preset dropdown button
        beginPath();
        roundedRect(x, btnY, presetBtnW, btnH, 6.0f);
        fillPaint(buttonGradient(x, btnY, btnH, presetDropdownOpen));
        fill();
        closePath();
        beginPath();
        roundedRect(x, btnY, presetBtnW, btnH, 6.0f);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, presetDropdownOpen ? 0.18f : 0.06f));
        stroke();
        closePath();

        fontSize(13.0f);
        fillColor(presetDropdownOpen ? kColorTextDark : kColorTextPrimary);
        textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
        text(x + 12.0f, btnY + btnH * 0.5f, ("Preset: " + activePresetName).c_str(), nullptr);
        textAlign(ALIGN_RIGHT | ALIGN_MIDDLE);
        text(x + presetBtnW - 12.0f, btnY + btnH * 0.5f, presetDropdownOpen ? "^" : "v", nullptr);
        x += presetBtnW + gap;

        drawButton(x, btnY, newBtnW, btnH, "+ New", false);
        x += newBtnW + gap;

        drawButton(x, btnY, saveBtnW, btnH, "Save", false);
        x += saveBtnW + gap;

        // Meaningful for a saved custom preset (deletes it) or an active
        // factory preset (reverts its override if edited, otherwise hides
        // it - see deleteActiveFactoryPreset()); dimmed only for the blank
        // "Untitled" canvas, which has nothing to delete.
        const bool canDelete = isActivePresetCustom() || isFactoryPresetName(activePresetName);
        drawButton(x, btnY, deleteBtnW, btnH, "Delete", false, canDelete ? 1.0f : 0.35f);
        x += deleteBtnW + gap;

        drawButton(x, btnY, tunerBtnW, btnH, "Tuner", paramValues[kParamTunerOn] > 0.5f);
        x += tunerBtnW + gap;

        // A/B compare - see switchABSlot()'s comment. Drawn as a tight
        // pair (2px gap) rather than two independent buttons, so it reads
        // as one segmented control instead of two unrelated ones.
        drawButton(x, btnY, abBtnW, btnH, "A", abActiveSlot == 'A');
        x += abBtnW + 2.0f;
        drawButton(x, btnY, abBtnW, btnH, "B", abActiveSlot == 'B');
        x += abBtnW + gap;

        drawButton(x, btnY, exportBtnW, btnH, "Export", false);
        x += exportBtnW + gap;

        drawButton(x, btnY, importBtnW, btnH, "Import", false);
        x += importBtnW + gap;

        if (saveToastAlpha > 0.0f)
        {
            fontSize(12.0f);
            fillColor(kColorOn.withAlpha(std::min(1.0f, saveToastAlpha * 3.0f)));
            textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
            text(x, btnY + btnH * 0.5f, saveToastText.c_str(), nullptr);
        }
    }

    void drawPresetDropdown()
    {
        if (dropdownAnim < 0.001f)
            return;

        // Keep the offset valid if the row list or available height changed
        // while the menu was open (window resize, "Restore Hidden", ...).
        setPresetMenuScroll(presetMenuScroll);

        // Fade in/out and settle down into place, instead of popping
        // instantly - and everything below rides on one global alpha
        // instead of every fillColor/strokeColor needing its own.
        save();
        globalAlpha(dropdownAnim);

        const float dropX = 12.0f;
        const float dropY = kTopBarHeight + kControlBarHeight + (1.0f - dropdownAnim) * -8.0f;
        const float dropW = 220.0f;
        const std::vector<uint32_t> visibleFactory = visibleFactoryIndices();
        const float dropH = presetMenuHeight();

        beginPath();
        rect(dropX - 20.0f, dropY - 10.0f, dropW + 40.0f, dropH + 40.0f);
        fillPaint(boxGradient(dropX, dropY + 4.0f, dropW, dropH, 6.0f, 16.0f, Color(0, 0, 0, 0.5f), Color(0, 0, 0, 0.0f)));
        fill();
        closePath();

        beginPath();
        roundedRect(dropX, dropY, dropW, dropH, 6.0f);
        fillColor(kColorDropdownBg);
        fill();
        closePath();

        // Clip everything below (row highlights, text) to the rounded box so
        // a highlighted first/last row doesn't square off the corners.
        save();
        scissor(dropX, dropY, dropW, dropH);

        float rowY = dropY - presetMenuScroll;

        fontSize(10.5f);
        fillColor(kColorTextMuted);
        textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
        textLetterSpacing(1.0f);
        text(dropX + 10.0f, rowY + kDropdownRowH * 0.5f, "FACTORY", nullptr);
        textLetterSpacing(0.0f);
        rowY += kDropdownRowH;

        for (uint32_t i : visibleFactory)
        {
            drawPresetRow(dropX, rowY, dropW, kPresets[i].name, kPresets[i].name == activePresetName,
                          isFactoryPresetOverridden(kPresets[i].name));
            rowY += kDropdownRowH;
        }

        if (!hiddenFactoryPresets.empty())
        {
            // Not a preset row - drawPresetRow() assumes an active/inactive
            // toggle state and a click that loads a preset, neither of which
            // applies here, so this gets its own small block instead.
            const bool isHovered = (lastMouseX >= dropX && lastMouseX < dropX + dropW &&
                                     lastMouseY >= rowY && lastMouseY < rowY + kDropdownRowH);
            if (isHovered)
            {
                beginPath();
                rect(dropX, rowY, dropW, kDropdownRowH);
                fillColor(Color(255, 255, 255, 0.07f));
                fill();
                closePath();
            }
            fontSize(12.0f);
            fillColor(kColorButtonAccent);
            textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
            const std::string restoreLabel = "Restore Hidden (" + std::to_string(hiddenFactoryPresets.size()) + ")";
            text(dropX + 14.0f, rowY + kDropdownRowH * 0.5f, restoreLabel.c_str(), nullptr);
            rowY += kDropdownRowH;
        }

        if (!customPresets.empty())
        {
            beginPath();
            rect(dropX + 10.0f, rowY, dropW - 20.0f, 1.0f);
            fillColor(Color(255, 255, 255, 0.08f));
            fill();
            closePath();

            fontSize(10.5f);
            fillColor(kColorTextMuted);
            textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
            textLetterSpacing(1.0f);
            text(dropX + 10.0f, rowY + kDropdownRowH * 0.5f, "CUSTOM", nullptr);
            textLetterSpacing(0.0f);
            rowY += kDropdownRowH;

            for (const CustomPreset& p : customPresets)
            {
                drawPresetRow(dropX, rowY, dropW, p.name.c_str(), p.name == activePresetName);
                rowY += kDropdownRowH;
            }
        }

        const float contentH = presetMenuContentHeight();
        if (contentH > dropH)
        {
            const float thumbH = std::max(24.0f, dropH * dropH / contentH);
            const float thumbY = dropY + (dropH - thumbH) * presetMenuScroll / (contentH - dropH);
            beginPath();
            roundedRect(dropX + dropW - 6.0f, thumbY + 2.0f, 3.0f, thumbH - 4.0f, 1.5f);
            fillColor(Color(255, 255, 255, 0.3f));
            fill();
            closePath();
        }

        restore(); // matches the scissor save()

        beginPath();
        roundedRect(dropX, dropY, dropW, dropH, 6.0f);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, 0.08f));
        stroke();
        closePath();

        restore(); // matches the globalAlpha save()
    }

    void drawPresetRow(float rowX, float rowY, float rowW, const char* name, bool isActive, bool showModifiedDot = false)
    {
        const bool isHovered = (lastMouseX >= rowX && lastMouseX < rowX + rowW &&
                                 lastMouseY >= rowY && lastMouseY < rowY + kDropdownRowH);

        if (isActive)
        {
            beginPath();
            rect(rowX, rowY, rowW, kDropdownRowH);
            fillPaint(linearGradient(rowX, rowY, rowX, rowY + kDropdownRowH,
                                      Color(kColorButtonAccent, Color(255, 255, 255), 0.2f), kColorButtonAccent));
            fill();
            closePath();
            beginPath();
            rect(rowX, rowY, 3.0f, kDropdownRowH);
            fillColor(Color(255, 255, 255, 0.5f));
            fill();
            closePath();
        }
        else if (isHovered)
        {
            // Hover feedback - the dropdown previously gave no indication of
            // which row the cursor was over.
            beginPath();
            rect(rowX, rowY, rowW, kDropdownRowH);
            fillColor(Color(255, 255, 255, 0.07f));
            fill();
            closePath();
        }

        fontSize(13.0f);
        fillColor(isActive ? kColorTextDark : kColorTextPrimary);
        textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
        text(rowX + 14.0f, rowY + kDropdownRowH * 0.5f, name, nullptr);

        if (showModifiedDot)
        {
            // Marks a factory preset with a saved override (see
            // factoryOverrides/saveFactoryOverride()) - distinguishes "this
            // row plays back what you edited and saved" from "this row
            // plays back the untouched factory default".
            beginPath();
            circle(rowX + rowW - 16.0f, rowY + kDropdownRowH * 0.5f, 3.0f);
            fillColor(isActive ? kColorTextDark.withAlpha(0.6f) : kColorButtonAccent);
            fill();
            closePath();
        }
    }

    void drawSaveModal(float width, float height)
    {
        if (!savingPreset)
            return;

        beginPath();
        rect(0.0f, 0.0f, width, height);
        fillColor(kColorModalOverlay.withAlpha(0.6f));
        fill();
        closePath();

        const float boxW = 360.0f, boxH = 150.0f;
        const float boxX = (width - boxW) * 0.5f;
        const float boxY = (height - boxH) * 0.5f;

        beginPath();
        rect(boxX - 30.0f, boxY - 20.0f, boxW + 60.0f, boxH + 60.0f);
        fillPaint(boxGradient(boxX, boxY + 6.0f, boxW, boxH, 10.0f, 22.0f, Color(0, 0, 0, 0.6f), Color(0, 0, 0, 0.0f)));
        fill();
        closePath();

        beginPath();
        roundedRect(boxX, boxY, boxW, boxH, 10.0f);
        fillPaint(linearGradient(boxX, boxY, boxX, boxY + boxH, Color(38, 38, 46), kColorModalBox));
        fill();
        closePath();
        beginPath();
        roundedRect(boxX, boxY, boxW, boxH, 10.0f);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, 0.08f));
        stroke();
        closePath();

        fontSize(15.0f);
        fillColor(kColorTextPrimary);
        textAlign(ALIGN_LEFT | ALIGN_TOP);
        text(boxX + 18.0f, boxY + 16.0f, "Save preset as:", nullptr);
        beginPath();
        rect(boxX + 18.0f, boxY + 38.0f, 32.0f, 2.0f);
        fillColor(kColorButtonAccent.withAlpha(0.8f));
        fill();
        closePath();

        const float fieldX = boxX + 18.0f, fieldY = boxY + 48.0f, fieldW = boxW - 36.0f, fieldH = 34.0f;
        beginPath();
        roundedRect(fieldX, fieldY, fieldW, fieldH, 5.0f);
        fillColor(kColorBackground);
        fill();
        closePath();
        beginPath();
        roundedRect(fieldX, fieldY, fieldW, fieldH, 5.0f);
        strokeWidth(1.0f);
        strokeColor(kColorButtonAccent.withAlpha(0.85f));
        stroke();
        closePath();

        fontSize(14.0f);
        textAlign(ALIGN_LEFT | ALIGN_MIDDLE);

        const float textX = fieldX + 10.0f;
        const float textY = fieldY + fieldH * 0.5f;
        DGL_NAMESPACE::Rectangle<float> bounds;

        if (nameInputBuffer.empty())
        {
            fillColor(kColorTextMuted.withAlpha(0.7f));
            text(textX, textY, "e.g. My Custom Tone", nullptr);

            // Nothing to select yet, so just show the blinking caret at the
            // start of the field - it's what makes the box read as focused.
            if (presetNameCaretOn)
            {
                beginPath();
                rect(textX, fieldY + 8.0f, 1.5f, fieldH - 16.0f);
                fillColor(kColorButtonAccent);
                fill();
                closePath();
            }
        }
        else
        {
            // Select-all paints the pre-filled name the same way a native
            // text box does, so the first keystroke visibly replaces it.
            if (presetNameSelectAll)
            {
                const float fullWidth = textBounds(0.0f, 0.0f, nameInputBuffer.c_str(), nullptr, bounds);
                beginPath();
                rect(textX - 1.5f, fieldY + 7.0f, fullWidth + 3.0f, fieldH - 14.0f);
                fillColor(kColorButtonAccent.withAlpha(0.28f));
                fill();
                closePath();
            }

            fillColor(kColorTextPrimary);
            text(textX, textY, nameInputBuffer.c_str(), nullptr);

            if (!presetNameSelectAll && presetNameCaretOn)
            {
                // Measure only the text before the caret so the cursor sits
                // in the right place instead of always at the end.
                float caretOffset = 0.0f;
                if (presetNameCaret > 0)
                {
                    const std::string prefix = nameInputBuffer.substr(0, presetNameCaret);
                    caretOffset = textBounds(0.0f, 0.0f, prefix.c_str(), nullptr, bounds);
                }

                beginPath();
                rect(textX + caretOffset, fieldY + 8.0f, 1.5f, fieldH - 16.0f);
                fillColor(kColorButtonAccent);
                fill();
                closePath();
            }
        }

        const float btnW = 100.0f, btnH = 34.0f;
        const float saveX = boxX + boxW - btnW - 18.0f;
        const float cancelX = saveX - btnW - 12.0f;
        const float btnY = boxY + boxH - btnH - 18.0f;

        drawButton(cancelX, btnY, btnW, btnH, "Cancel", false);
        drawButton(saveX, btnY, btnW, btnH, "Save", true);
    }

    // Standalone-only audio panel opened by the top-bar Settings button. A
    // plain modal (rather than a docked sidebar) keeps every control in one
    // place and leaves the plugin UI byte-for-byte unchanged, since plugin
    // builds never set standaloneAudioAvailable.
    void drawAudioSettingsModal(float width, float height)
    {
        if (!audioSettingsOpen)
            return;

        beginPath();
        rect(0.0f, 0.0f, width, height);
        fillColor(kColorModalOverlay.withAlpha(0.6f));
        fill();
        closePath();

        const float boxX = (width - kAudioSettingsBoxW) * 0.5f;
        const float boxY = (height - kAudioSettingsBoxH) * 0.5f;

        beginPath();
        rect(boxX - 30.0f, boxY - 20.0f, kAudioSettingsBoxW + 60.0f, kAudioSettingsBoxH + 60.0f);
        fillPaint(boxGradient(boxX, boxY + 6.0f, kAudioSettingsBoxW, kAudioSettingsBoxH, 10.0f, 22.0f,
                              Color(0, 0, 0, 0.6f), Color(0, 0, 0, 0.0f)));
        fill();
        closePath();

        beginPath();
        roundedRect(boxX, boxY, kAudioSettingsBoxW, kAudioSettingsBoxH, 10.0f);
        fillPaint(linearGradient(boxX, boxY, boxX, boxY + kAudioSettingsBoxH, Color(38, 38, 46), kColorModalBox));
        fill();
        closePath();
        beginPath();
        roundedRect(boxX, boxY, kAudioSettingsBoxW, kAudioSettingsBoxH, 10.0f);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, 0.08f));
        stroke();
        closePath();

        fontSize(16.0f);
        fillColor(kColorTextPrimary);
        textAlign(ALIGN_LEFT | ALIGN_TOP);
        text(boxX + 20.0f, boxY + 16.0f, "Audio Settings", nullptr);

        fontSize(10.5f);
        fillColor(kColorTextMuted);
        text(boxX + 20.0f, boxY + 41.0f,
             "Standalone app - changes take effect immediately.", nullptr);

        // Same geometry as audioSettingsArrowHit(), so what is drawn and
        // what is clickable can never drift apart.
        const float arrowW = 28.0f, arrowH = 26.0f;
        const float rightArrowX = boxX + kAudioSettingsBoxW - 20.0f - arrowW;
        const float leftArrowX = rightArrowX - 6.0f - arrowW;
        const float valueRightX = leftArrowX - 14.0f;
        const float valueMaxW = valueRightX - (boxX + 150.0f);

        auto drawRow = [&](int row, const char* label, const std::string& value)
        {
            const float rowY = boxY + kAudioSettingsRowsTop + row * kAudioSettingsRowH;
            const float centerY = rowY + kAudioSettingsRowH * 0.5f;

            fontSize(13.0f);
            fillColor(kColorTextPrimary);
            textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
            text(boxX + 20.0f, centerY, label, nullptr);

            // Port names come straight from the audio server and can be
            // longer than the panel, so shrink them rather than letting
            // them run into the stepper arrows.
            const std::string shown = truncateToFit(value, valueMaxW);
            fillColor(kColorTextMuted);
            textAlign(ALIGN_RIGHT | ALIGN_MIDDLE);
            text(valueRightX, centerY, shown.c_str(), nullptr);

            const float arrowY = rowY + (kAudioSettingsRowH - arrowH) * 0.5f;
            drawButton(leftArrowX, arrowY, arrowW, arrowH, "<", false);
            drawButton(rightArrowX, arrowY, arrowW, arrowH, ">", false);

            beginPath();
            rect(boxX + 20.0f, rowY + kAudioSettingsRowH - 1.0f, kAudioSettingsBoxW - 40.0f, 1.0f);
            fillColor(Color(255, 255, 255, 0.05f));
            fill();
            closePath();
        };

        const int sampleRate = ampforgeStandaloneAudioGetSampleRate();
        const int bufferSize = ampforgeStandaloneAudioGetBufferSize();

        char sampleRateText[64];
        if (sampleRate > 0)
            std::snprintf(sampleRateText, sizeof(sampleRateText), "%d Hz", sampleRate);
        else
            std::snprintf(sampleRateText, sizeof(sampleRateText), "Unknown");

        char bufferText[96];
        if (bufferSize > 0)
        {
            const double latencyMs = (sampleRate > 0)
                ? (1000.0 * static_cast<double>(bufferSize) / static_cast<double>(sampleRate))
                : 0.0;
            std::snprintf(bufferText, sizeof(bufferText), "%d samples (%.1f ms)", bufferSize, latencyMs);
        }
        else
        {
            std::snprintf(bufferText, sizeof(bufferText), "Unknown");
        }

        auto portLabel = [](const std::vector<std::string>& options, int index) -> std::string
        {
            if (index >= 0 && index < static_cast<int>(options.size()) && !options[static_cast<size_t>(index)].empty())
                return options[static_cast<size_t>(index)];
            return "Not connected";
        };

        drawRow(0, "Sample Rate", sampleRateText);
        drawRow(1, "Buffer Size", bufferText);
        drawRow(2, "Input", portLabel(audioInputOptions, audioInputIndex));
        drawRow(3, "Output", portLabel(audioOutputOptions, audioOutputIndex));

        if (!audioSettingsMessage.empty())
        {
            fontSize(11.0f);
            fillColor(audioSettingsMessageIsError ? kColorRemove : kColorTextMuted);
            textAlign(ALIGN_LEFT | ALIGN_TOP);
            const std::string message = truncateToFit(audioSettingsMessage, kAudioSettingsBoxW - 40.0f);
            text(boxX + 20.0f, boxY + 248.0f, message.c_str(), nullptr);
        }

        fontSize(10.0f);
        fillColor(kColorTextMuted.withAlpha(0.8f));
        textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
        text(boxX + 20.0f, boxY + 305.0f,
             "Lower buffer = lower latency, higher CPU load.", nullptr);

        const float btnW = 100.0f, btnH = 34.0f;
        const float closeX = boxX + kAudioSettingsBoxW - btnW - 18.0f;
        const float closeY = boxY + kAudioSettingsBoxH - btnH - 18.0f;
        drawButton(closeX, closeY, btnW, btnH, "Close", true);
    }

    // Standalone-only "Updates" dialog. This is the whole update experience:
    // the app checks GitHub once at launch (and again on demand here), says
    // what it found, and on Linux x86_64 - where the release asset and its
    // SHA-256 can be verified - offers a one-click replacement of the
    // standalone executable. Plugin builds never open it because
    // standaloneApp stays false; plugin users update through the installer
    // or their package manager instead.
    void drawUpdateModal(float width, float height)
    {
        if (!updateDialogOpen)
            return;

        beginPath();
        rect(0.0f, 0.0f, width, height);
        fillColor(kColorModalOverlay.withAlpha(0.6f));
        fill();
        closePath();

        const float boxX = (width - kUpdateBoxW) * 0.5f;
        const float boxY = (height - kUpdateBoxH) * 0.5f;

        beginPath();
        rect(boxX - 30.0f, boxY - 20.0f, kUpdateBoxW + 60.0f, kUpdateBoxH + 60.0f);
        fillPaint(boxGradient(boxX, boxY + 6.0f, kUpdateBoxW, kUpdateBoxH, 10.0f, 22.0f,
                              Color(0, 0, 0, 0.6f), Color(0, 0, 0, 0.0f)));
        fill();
        closePath();

        beginPath();
        roundedRect(boxX, boxY, kUpdateBoxW, kUpdateBoxH, 10.0f);
        fillPaint(linearGradient(boxX, boxY, boxX, boxY + kUpdateBoxH, Color(38, 38, 46), kColorModalBox));
        fill();
        closePath();
        beginPath();
        roundedRect(boxX, boxY, kUpdateBoxW, kUpdateBoxH, 10.0f);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, 0.08f));
        stroke();
        closePath();

        const std::string currentVersion = updateInfo.currentVersion.empty()
            ? AmpForgeUpdate::Checker::currentVersion()
            : updateInfo.currentVersion;

        fontSize(16.0f);
        fillColor(kColorTextPrimary);
        textAlign(ALIGN_LEFT | ALIGN_TOP);
        text(boxX + 20.0f, boxY + 16.0f, "Updates", nullptr);

        fontSize(10.5f);
        fillColor(kColorTextMuted);
        textAlign(ALIGN_LEFT | ALIGN_TOP);
        const std::string subtitle = "AmpForge " + currentVersion +
                                     " - checked against GitHub Releases.";
        text(boxX + 20.0f, boxY + 41.0f, truncateToFit(subtitle, kUpdateBoxW - 40.0f).c_str(), nullptr);

        // The headline status uses the same colour language as the rest of
        // the UI: red for failure, accent for "something to do", muted for
        // everything else.
        std::string headline;
        std::string detail;
        Color headlineColor = kColorTextPrimary;

        switch (updateInfo.status)
        {
        case AmpForgeUpdate::CheckStatus::NotStarted:
            headline = "Not checked yet.";
            break;
        case AmpForgeUpdate::CheckStatus::Checking:
            headline = "Checking GitHub for updates...";
            headlineColor = kColorTextMuted;
            break;
        case AmpForgeUpdate::CheckStatus::UpToDate:
            headline = "You're running the latest version.";
            headlineColor = kColorOn;
            break;
        case AmpForgeUpdate::CheckStatus::Available:
            headline = "Version " + updateInfo.latestVersion + " is available.";
            detail = "You have " + currentVersion + ".";
            headlineColor = kColorButtonAccent;
            break;
        case AmpForgeUpdate::CheckStatus::Error:
            headline = updateInfo.message.empty()
                ? "Could not check for updates."
                : updateInfo.message;
            headlineColor = kColorRemove;
            break;
        }

        fontSize(13.0f);
        fillColor(headlineColor);
        textAlign(ALIGN_LEFT | ALIGN_TOP);
        text(boxX + 20.0f, boxY + 82.0f,
             truncateToFit(headline, kUpdateBoxW - 40.0f).c_str(), nullptr);

        if (!detail.empty())
        {
            fontSize(11.0f);
            fillColor(kColorTextMuted);
            text(boxX + 20.0f, boxY + 106.0f, detail.c_str(), nullptr);
        }

        // Auto-install progress/result (Linux only). Shown in the same spot
        // whether it succeeded or failed so the dialog never jumps around.
        if (updateInstall.status != AmpForgeUpdate::InstallStatus::Idle)
        {
            Color installColor = kColorTextMuted;
            if (updateInstall.status == AmpForgeUpdate::InstallStatus::Done)
                installColor = kColorOn;
            else if (updateInstall.status == AmpForgeUpdate::InstallStatus::Error)
                installColor = kColorRemove;
            else if (updateInstall.status == AmpForgeUpdate::InstallStatus::Running)
                installColor = kColorButtonAccent;

            fontSize(11.0f);
            fillColor(installColor);
            textAlign(ALIGN_LEFT | ALIGN_TOP);
            text(boxX + 20.0f, boxY + 134.0f,
                 truncateToFit(updateInstall.message, kUpdateBoxW - 40.0f).c_str(), nullptr);
        }

        // A short explanation of what the buttons below will actually do.
        // This is deliberately explicit: silently replacing a binary is
        // exactly the behaviour this update model avoids everywhere except
        // this opt-in Linux standalone path.
        std::string note;
        if (updateInfo.status == AmpForgeUpdate::CheckStatus::Available &&
            updateChecker.canAutoInstall(updateInfo))
        {
            note = "Install downloads the release, verifies its SHA-256, and replaces this executable.";
        }
        else if (updateInfo.status == AmpForgeUpdate::CheckStatus::Available)
        {
            note = "Use the release page to download the new version for your platform.";
        }
        else
        {
            note = "Plugins update through the installer or a package manager.";
        }

        fontSize(10.5f);
        fillColor(kColorTextMuted.withAlpha(0.85f));
        textAlign(ALIGN_LEFT | ALIGN_TOP);
        text(boxX + 20.0f, boxY + 176.0f,
             truncateToFit(note, kUpdateBoxW - 40.0f).c_str(), nullptr);

        // Same geometry as handleUpdateClick() so drawing and hit-testing
        // stay in lockstep (only the buttons that are actually live are
        // drawn, and the hit-test applies the same conditions).
        const float btnW = 120.0f, btnH = 34.0f, gap = 10.0f;
        const float btnY = boxY + kUpdateBoxH - btnH - 18.0f;
        const float closeX = boxX + kUpdateBoxW - btnW - 18.0f;
        const float releaseX = closeX - gap - btnW;
        const float installX = releaseX - gap - btnW;
        const float checkX = boxX + 18.0f;
        const float checkW = 120.0f;

        drawButton(checkX, btnY, checkW, btnH, "Check again", false);

        if (!updateInfo.releaseUrl.empty())
            drawButton(releaseX, btnY, btnW, btnH, "Release page", false);

        if (updateChecker.canAutoInstall(updateInfo) &&
            updateInstall.status != AmpForgeUpdate::InstallStatus::Running &&
            updateInstall.status != AmpForgeUpdate::InstallStatus::Done)
        {
            drawButton(installX, btnY, btnW, btnH, "Install update", true);
        }

        drawButton(closeX, btnY, btnW, btnH, "Close", true);
    }

    // ---------------------------------------------------------- TONE3000
    //
    // The NAM and Cabinet cards each get a small "TONE3000" button next to
    // their file-loader button. Pressing it opens this dialog, which is the
    // whole TONE3000 experience on AmpForge's side: a short explainer on
    // first use, then "waiting in the browser", an optional model picker, the
    // download, and the result. The Library tab is the "look at your NAM
    // files" half: every downloaded model and IR, with the metadata that is
    // actually readable out of the file (architecture, sample rate, the
    // modeled_by/gear/tone_type fields from the .nam header) plus where it
    // came from.
    //
    // The network work lives in Tone3000.cpp; everything here only reads
    // snapshots and calls begin()/chooseModel()/cancel(). That keeps the
    // audio-thread-adjacent UI code free of sockets and curl.

    struct Tone3000Geom
    {
        float boxX = 0.0f;
        float boxY = 0.0f;
        float tabY = 0.0f;
        float tabW = 86.0f;
        float tabH = 26.0f;
        float browseTabX = 0.0f;
        float libraryTabX = 0.0f;
        float bodyTop = 0.0f;
        float bodyBottom = 0.0f;
        float footerY = 0.0f;
        float listX = 0.0f;
        float listY = 0.0f;
        float listW = 0.0f;
        float listH = 0.0f;
        float detailX = 0.0f;
        float detailW = 0.0f;
    };

    // One source of truth for the dialog's geometry - drawing and hit-testing
    // both call this, so a button can never be drawn somewhere it can't be
    // clicked (the update dialog keeps the same discipline by hand).
    Tone3000Geom tone3000Geom() const
    {
        Tone3000Geom g;
        g.boxX = (viewWidth() - kTone3000BoxW) * 0.5f;
        g.boxY = (viewHeight() - kTone3000BoxH) * 0.5f;
        g.tabY = g.boxY + 16.0f;
        g.libraryTabX = g.boxX + kTone3000BoxW - 22.0f - g.tabW;
        g.browseTabX = g.libraryTabX - 8.0f - g.tabW;
        g.bodyTop = g.boxY + 78.0f;
        g.bodyBottom = g.boxY + kTone3000BoxH - 58.0f;
        g.footerY = g.boxY + kTone3000BoxH - 44.0f;
        g.listX = g.boxX + 22.0f;
        g.listY = g.bodyTop + 40.0f;
        g.listW = 296.0f;
        g.listH = g.bodyBottom - g.listY;
        g.detailX = g.listX + g.listW + 14.0f;
        g.detailW = g.boxX + kTone3000BoxW - 22.0f - g.detailX;
        return g;
    }

    bool tone3000IsNam() const
    {
        return tone3000Kind == AmpForgeTone3000::AssetKind::Nam;
    }

    const char* tone3000SlotName() const
    {
        return tone3000IsNam() ? "NAM" : "Cabinet";
    }

    // The small tab/filter pill used for Browse/Library and All/NAM/IR.
    void drawTone3000Chip(float x, float y, float w, float h, const char* label, bool selected)
    {
        beginPath();
        roundedRect(x, y, w, h, 5.0f);
        fillColor(selected ? kColorButtonAccent.withAlpha(0.20f) : Color(255, 255, 255, 0.045f));
        fill();
        closePath();
        beginPath();
        roundedRect(x, y, w, h, 5.0f);
        strokeWidth(1.0f);
        strokeColor(selected ? kColorButtonAccent.withAlpha(0.70f) : Color(255, 255, 255, 0.09f));
        stroke();
        closePath();

        fontSize(11.0f);
        fillColor(selected ? kColorButtonAccent : kColorTextMuted);
        textAlign(ALIGN_CENTER | ALIGN_MIDDLE);
        text(x + w * 0.5f, y + h * 0.5f, label, nullptr);
    }

    // Breaks a sentence into lines no wider than maxWidth at the current font
    // size. Returns the lines separately rather than one string with '\n'
    // between them: NanoVG's text() here does not break on newlines (it draws
    // the paragraph as one clipped line), so the caller has to place each
    // line itself - that is what drawWrappedText() below is for. A single
    // word wider than the column (a long URL, a mangled name) is truncated
    // rather than allowed to run into the dialog's edge.
    std::vector<std::string> wrapTextLines(const std::string& text, float maxWidth)
    {
        DGL_NAMESPACE::Rectangle<float> bounds;
        std::vector<std::string> lines;
        std::string line;
        std::size_t index = 0;

        while (index < text.size())
        {
            const std::size_t space = text.find(' ', index);
            std::string word = text.substr(index, space == std::string::npos ? std::string::npos : space - index);
            index = (space == std::string::npos) ? text.size() : space + 1;
            if (word.empty())
                continue;

            if (textBounds(0.0f, 0.0f, word.c_str(), nullptr, bounds) > maxWidth)
                word = truncateToFit(word, maxWidth);

            const std::string attempt = line.empty() ? word : (line + " " + word);
            if (line.empty() || textBounds(0.0f, 0.0f, attempt.c_str(), nullptr, bounds) <= maxWidth)
            {
                line = attempt;
            }
            else
            {
                lines.push_back(line);
                line = word;
            }
        }

        if (!line.empty())
            lines.push_back(line);
        return lines;
    }

    // Draws lines from wrapTextLines() one under another, each lineHeight
    // apart (top-aligned, same as every other ALIGN_TOP|ALIGN_LEFT block in
    // the TONE3000 dialog). Callers set fontSize()/fillColor()/textAlign()
    // first; wrapping and drawing then use the same font metrics.
    void drawWrappedText(float x, float y, const std::vector<std::string>& lines, float lineHeight)
    {
        for (std::size_t i = 0; i < lines.size(); ++i)
            text(x, y + static_cast<float>(i) * lineHeight, lines[i].c_str(), nullptr);
    }

    // A rotating arc - the same "something is happening" language the update
    // dialog uses text for, but the downloads here take long enough that a
    // still image would look stuck.
    void drawTone3000Spinner(float cx, float cy, float radius)
    {
        const float seconds = std::chrono::duration<float>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const float phase = std::fmod(seconds * 2.4f, 2.0f * static_cast<float>(M_PI));

        beginPath();
        arc(cx, cy, radius, 0.0f, 2.0f * static_cast<float>(M_PI), CW);
        strokeWidth(3.0f);
        strokeColor(Color(255, 255, 255, 0.10f));
        stroke();
        closePath();

        beginPath();
        arc(cx, cy, radius, phase, phase + 1.9f, CW);
        strokeWidth(3.0f);
        strokeColor(kColorButtonAccent);
        stroke();
        closePath();
    }

    // Small four-point sparkle used as the TONE3000 pill's icon - it reads
    // as "fetch something new" without needing a second toolbar icon.
    void drawSparkIcon(float cx, float cy, float r, const Color& color, float alpha)
    {
        const float inner = r * 0.36f;
        beginPath();
        for (int i = 0; i < 8; ++i)
        {
            const float angle = -static_cast<float>(M_PI) * 0.5f +
                                static_cast<float>(i) * static_cast<float>(M_PI) * 0.25f;
            const float radius = (i % 2 == 0) ? r : inner;
            const float px = cx + std::cos(angle) * radius;
            const float py = cy + std::sin(angle) * radius;
            if (i == 0)
                moveTo(px, py);
            else
                lineTo(px, py);
        }
        closePath();
        fillColor(color.withAlpha(alpha));
        fill();
        closePath();
    }

    // The card-level entry point. Kept visibly lighter than the file-loader
    // chip: a ghost-accent pill with a hairline accent rim, a small sparkle
    // and an accent-colored label. The old solid blue gradient shouted as a
    // second primary button next to the loader; this reads as a quiet
    // "go get a file" shortcut that only brightens while a download for this
    // slot is actually running.
    void drawTone3000CardButton(float x, float centerY, bool nam, float alpha)
    {
        const float y = centerY - kFileLoaderH * 0.5f;
        const float w = kTone3000CardButtonW;
        const bool busy = tone3000Client.busy() && tone3000State.kind ==
                              (nam ? AmpForgeTone3000::AssetKind::Nam : AmpForgeTone3000::AssetKind::Ir);
        const Color accentLight = Color(kColorButtonAccent, Color(255, 255, 255), 0.28f);

        save();
        globalAlpha(alpha);

        beginPath();
        roundedRect(x, y, w, kFileLoaderH, kFileLoaderH * 0.5f);
        fillPaint(linearGradient(x, y, x, y + kFileLoaderH,
                                  kColorButtonAccent.withAlpha(busy ? 0.22f : 0.13f),
                                  kColorButtonAccent.withAlpha(busy ? 0.12f : 0.06f)));
        fill();
        closePath();
        beginPath();
        roundedRect(x, y, w, kFileLoaderH, kFileLoaderH * 0.5f);
        strokeWidth(1.0f);
        strokeColor(accentLight.withAlpha(busy ? 0.85f : 0.42f));
        stroke();
        closePath();

        // Sparkle + label, optically centered as one group. Offsets are
        // nudged a little for the wider busy label ("TONE3000...") so it
        // stays clear of the sparkle and inside the pill.
        const float cx = x + w * 0.5f;
        const float iconX = cx - (busy ? 38.0f : 32.0f);
        const float labelX = cx + (busy ? 7.0f : 6.0f);
        drawSparkIcon(iconX, centerY, 4.6f, accentLight, busy ? 0.75f : 1.0f);

        fontSize(10.5f);
        fillColor(accentLight);
        textAlign(ALIGN_CENTER | ALIGN_MIDDLE);
        textLetterSpacing(0.6f);
        text(labelX, centerY, busy ? "TONE3000..." : "TONE3000", nullptr);
        textLetterSpacing(0.0f);

        restore();
    }

    static void tone3000CardButtonRect(float fileLoaderX, float centerY, float& x, float& y)
    {
        x = fileLoaderX + kFileLoaderW + 8.0f;
        y = centerY - kFileLoaderH * 0.5f;
    }

    bool isTone3000Slot(const PedalDef& def) const
    {
        if (def.stateKey == nullptr)
            return false;
        if (!AmpForgeTone3000::Client::configured())
            return false; // empty -DAMPFORGE_TONE3000_CLIENT_ID = no button at all
        return std::strcmp(def.stateKey, kNamModelStateKey) == 0 ||
               std::strcmp(def.stateKey, kCabinetIRStateKey) == 0;
    }

    void openTone3000(bool nam)
    {
        tone3000Open = true;
        libraryFromCard = false;
        tone3000Tab = 0;
        tone3000Kind = nam ? AmpForgeTone3000::AssetKind::Nam : AmpForgeTone3000::AssetKind::Ir;
        tone3000DetailsNote.clear();
        tone3000Client.loadStoredSession();
        tone3000State = tone3000Client.snapshot();
        tone3000SeenRevision = tone3000State.revision;
        refreshTone3000Library();
        tone3000NextLibraryScan = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(static_cast<int>(kTone3000LibraryRefreshSec * 1000.0f));

        // Returning users get the browser straight away - that is the whole
        // promise of the button ("press it and pick a tone"). A previous
        // result/error is not shown again; only a genuinely in-flight flow
        // (or the very first run) waits for the user.
        const auto phase = tone3000State.phase;
        if (tone3000State.onboarded && !tone3000Client.busy() &&
            (phase == AmpForgeTone3000::Phase::Idle ||
             phase == AmpForgeTone3000::Phase::Done ||
             phase == AmpForgeTone3000::Phase::Error))
        {
            startTone3000Flow();
        }

        repaint();
    }

    void startTone3000Flow()
    {
        tone3000DetailsNote.clear();

        // The user has now seen the explainer and acted on it, so the next
        // open can go straight to the browser. Persisted with the tokens.
        tone3000Client.markOnboarded();
        tone3000State.onboarded = true;

        tone3000Client.begin(tone3000Kind);
        tone3000State = tone3000Client.snapshot();
        tone3000SeenRevision = tone3000State.revision;
        repaint();
    }

    void closeTone3000()
    {
        // A running flow keeps going if the user just closes the dialog -
        // cancelling here would throw away a download that is nearly done.
        // The flow's own "Cancel" button is the way to actually stop it.
        tone3000Open = false;
        repaint();
    }

    void refreshTone3000Library()
    {
        tone3000Library = AmpForgeTone3000::Client::scanLibrary();
        if (tone3000Selected >= static_cast<int>(tone3000Library.size()))
            tone3000Selected = tone3000Library.empty() ? -1 : static_cast<int>(tone3000Library.size()) - 1;
    }

    // The path currently in the NAM slot, straight from stateValues - the
    // same source the sidebar and the card's file-loader button read.
    std::string loadedNamPath() const
    {
        const auto it = stateValues.find(kNamModelStateKey);
        return (it != stateValues.end()) ? it->second : std::string();
    }

    // Windows paths are case-insensitive and DPF state values can arrive with
    // whatever separators the host was handed, so the loaded path and a
    // scanned library path are compared in one normalised form.
    static std::string comparablePath(const std::string& path)
    {
        std::string out;
        out.reserve(path.size());
        for (char c : path)
        {
            if (c == '\\')
                out += '/';
            else
                out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return out;
    }

    // Opens the dialog straight on the Library tab, with `path` selected -
    // the sidebar's "Details" link. Nothing is downloaded or started here;
    // it is purely the "let me look at what I loaded" path.
    void openTone3000ForPath(const std::string& path)
    {
        tone3000Open = true;
        libraryFromCard = false;
        tone3000Tab = 1;
        // "Show me this file" means show everything - a leftover NAM/IR
        // filter from an earlier visit must not hide the row being asked for.
        tone3000LibraryFilter = 0;
        libraryFolder.clear();
        libraryFolderListOpen = false;
        tone3000DetailsNote.clear();
        tone3000Client.loadStoredSession();
        tone3000State = tone3000Client.snapshot();
        tone3000SeenRevision = tone3000State.revision;
        refreshTone3000Library();

        tone3000Selected = -1;
        const std::string wanted = comparablePath(path);
        for (std::size_t i = 0; i < tone3000Library.size(); ++i)
        {
            if (comparablePath(tone3000Library[i].path) == wanted)
            {
                tone3000Selected = static_cast<int>(i);
                break;
            }
        }

        tone3000NextLibraryScan = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(static_cast<int>(kTone3000LibraryRefreshSec * 1000.0f));
        repaint();
    }

    // Indexes into tone3000Library that survive the All/NAM/IR filter.
    std::vector<int> tone3000FilteredIndices() const
    {
        std::vector<int> indices;
        indices.reserve(tone3000Library.size());
        for (std::size_t i = 0; i < tone3000Library.size(); ++i)
        {
            const bool isNam = tone3000Library[i].kind == AmpForgeTone3000::AssetKind::Nam;
            const bool kindMatches = tone3000LibraryFilter == 0 || (tone3000LibraryFilter == 1 && isNam) ||
                                     (tone3000LibraryFilter == 2 && !isNam);
            if (kindMatches && inLibraryFolder(tone3000Library[i].path, libraryFolder))
                indices.push_back(static_cast<int>(i));
        }

        // The full list is newest first; inside one folder, names are easier
        // to follow.
        if (!libraryFolder.empty())
            std::sort(indices.begin(), indices.end(), [this](int a, int b) {
                return comparablePath(tone3000Library[static_cast<std::size_t>(a)].path) <
                       comparablePath(tone3000Library[static_cast<std::size_t>(b)].path);
            });
        return indices;
    }

    static std::string parentFolder(const std::string& path)
    {
        return std::filesystem::path(path).parent_path().string();
    }

    // Whether a file belongs to `folder` ("" = all), counting its subfolders
    // when that switch is on.
    bool inLibraryFolder(const std::string& path, const std::string& folder) const
    {
        if (folder.empty())
            return true;
        const std::string parent = comparablePath(parentFolder(path));
        const std::string wanted = comparablePath(folder);
        return parent == wanted || (librarySubfolders && parent.compare(0, wanted.size() + 1, wanted + "/") == 0);
    }

    // Every folder with files in the library, and how many it has.
    std::vector<std::pair<std::string, int>> libraryFolders() const
    {
        std::map<std::string, int> counts;
        for (const AmpForgeTone3000::LibraryEntry& entry : tone3000Library)
            counts[parentFolder(entry.path)] = 0;
        for (auto& folder : counts)
            for (const AmpForgeTone3000::LibraryEntry& entry : tone3000Library)
                folder.second += inLibraryFolder(entry.path, folder.first) ? 1 : 0;
        return { counts.begin(), counts.end() };
    }

    static constexpr float kAddFolderButtonW = 190.0f;

    bool showAddFolderButton() const
    {
        return libraryFromCard && AmpForgeTone3000::Client::canPickFolder();
    }

    // Opens the system's folder dialog; uiIdle() picks up the answer.
    void startAddFolder()
    {
        if (!pickedFolder.valid())
            pickedFolder = std::async(std::launch::async, AmpForgeTone3000::Client::pickFolder);
    }

    // Folder rows start with "Add folder...", where the system has a dialog
    // for it, and "All folders".
    static std::size_t allFoldersRow() { return AmpForgeTone3000::Client::canPickFolder() ? 1 : 0; }

    // Rows in the list on the left: files, or folders while picking one.
    std::size_t libraryRowCount() const
    {
        return libraryFolderListOpen ? libraryFolders().size() + allFoldersRow() + 1 : tone3000FilteredIndices().size();
    }

    static constexpr float kLibraryFolderChipX = 204.0f;
    static constexpr float kLibraryFolderChipW = 156.0f;
    static constexpr float kLibrarySubfoldersX = kLibraryFolderChipX + kLibraryFolderChipW + 8.0f;
    static constexpr float kLibrarySubfoldersW = 92.0f;

    void drawLibraryFolderRows(const Tone3000Geom& g)
    {
        const auto folders = libraryFolders();
        save();
        scissor(g.listX, g.listY, g.listW, g.listH);
        const std::size_t allRow = allFoldersRow();
        for (std::size_t row = 0; row <= folders.size() + allRow; ++row)
        {
            const float rowY = g.listY + static_cast<float>(row) * kTone3000RowH - tone3000LibraryScroll;
            if (rowY + kTone3000RowH < g.listY || rowY > g.listY + g.listH)
                continue;

            const bool isAdd = row < allRow;
            const bool isFolder = row > allRow;
            const std::string path = isFolder ? folders[row - allRow - 1].first : std::string();
            const int count = isFolder ? folders[row - allRow - 1].second : static_cast<int>(tone3000Library.size());
            const std::string name = isAdd ? "+ Add folder..."
                                           : (isFolder ? std::filesystem::path(path).filename().string() : "All folders");

            beginPath();
            roundedRect(g.listX, rowY + 1.0f, g.listW, kTone3000RowH - 4.0f, 6.0f);
            fillColor(!isAdd && path == libraryFolder ? kColorButtonAccent.withAlpha(0.16f) : Color(255, 255, 255, 0.04f));
            fill();
            closePath();

            fontSize(12.0f);
            fillColor(kColorTextPrimary);
            textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
            text(g.listX + 10.0f, rowY + (isFolder ? 15.0f : 21.0f),
                 truncateToFit(name, g.listW - 60.0f).c_str(), nullptr);
            if (isAdd)
                continue;
            if (isFolder)
            {
                fontSize(10.0f);
                fillColor(kColorTextMuted);
                text(g.listX + 10.0f, rowY + 31.0f, truncateToFit(path, g.listW - 60.0f).c_str(), nullptr);
            }
            fontSize(11.0f);
            fillColor(kColorTextMuted);
            textAlign(ALIGN_RIGHT | ALIGN_MIDDLE);
            text(g.listX + g.listW - 12.0f, rowY + 21.0f, std::to_string(count).c_str(), nullptr);
        }
        restore();
    }

    // ---- Previous/next buttons under the file loader ----

    static void fileStepRect(float fileLoaderX, float centerY, bool next, bool hasMyFiles, float& x, float& y, float& w, float& h)
    {
        w = hasMyFiles ? 28.0f : (kFileLoaderW - 6.0f) * 0.5f;
        h = 22.0f;
        x = fileLoaderX + (next ? kFileLoaderW - w : 0.0f);
        y = centerY + kFileLoaderH * 0.5f + 8.0f;
    }

    // "My files", between the previous/next buttons of the NAM card.
    static void myFilesRect(float fileLoaderX, float centerY, float& x, float& y, float& w, float& h)
    {
        x = fileLoaderX + 28.0f + 5.0f;
        y = centerY + kFileLoaderH * 0.5f + 8.0f;
        w = kFileLoaderW - 2.0f * 33.0f;
        h = 22.0f;
    }

    void drawMyFilesButton(float fileLoaderX, float centerY, float alpha)
    {
        float x, y, w, h;
        myFilesRect(fileLoaderX, centerY, x, y, w, h);
        save();
        globalAlpha(alpha);
        beginPath();
        roundedRect(x, y, w, h, 6.0f);
        fillColor(Color(255, 255, 255, 0.05f));
        fill();
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, 0.14f));
        stroke();
        closePath();
        fontSize(11.0f);
        fillColor(kColorTextPrimary);
        textAlign(ALIGN_CENTER | ALIGN_MIDDLE);
        text(x + w * 0.5f, y + h * 0.5f, "My files", nullptr);
        restore();
    }

    // The Library on the folder of the loaded capture, to pick another one.
    void openMyFiles()
    {
        const std::string loaded = loadedNamPath();
        openTone3000ForPath(loaded);
        libraryFromCard = true;
        tone3000LibraryFilter = 1;
        if (tone3000Selected < 0)
        {
            // Nothing loaded, or kept somewhere the Library doesn't look.
            // With no files at all, the hint to add a folder shows instead.
            libraryFolderListOpen = !tone3000Library.empty();
            tone3000LibraryScroll = 0.0f;
            return;
        }
        libraryFolder = parentFolder(tone3000Library[static_cast<std::size_t>(tone3000Selected)].path);
        const std::vector<int> rows = tone3000FilteredIndices();
        const auto row = std::find(rows.begin(), rows.end(), tone3000Selected);
        tone3000LibraryScroll = static_cast<float>(row - rows.begin()) * kTone3000RowH; // clamped when drawn
    }

    void drawFileStepButtons(float fileLoaderX, float centerY, const PedalDef& def, float alpha)
    {
        const auto it = stateValues.find(def.stateKey);
        const bool enabled = it != stateValues.end() && !it->second.empty();
        save();
        globalAlpha(enabled ? alpha : alpha * 0.4f);
        for (const bool next : { false, true })
        {
            float x, y, w, h;
            fileStepRect(fileLoaderX, centerY, next, std::strcmp(def.stateKey, kNamModelStateKey) == 0, x, y, w, h);
            beginPath();
            roundedRect(x, y, w, h, 6.0f);
            fillColor(Color(255, 255, 255, 0.05f));
            fill();
            strokeWidth(1.0f);
            strokeColor(Color(255, 255, 255, 0.14f));
            stroke();
            closePath();

            const float cx = x + w * 0.5f;
            const float cy = y + h * 0.5f;
            const float dir = next ? 1.0f : -1.0f;
            beginPath();
            moveTo(cx - 2.5f * dir, cy - 4.5f);
            lineTo(cx + 2.5f * dir, cy);
            lineTo(cx - 2.5f * dir, cy + 4.5f);
            strokeWidth(1.6f);
            strokeColor(kColorTextPrimary);
            stroke();
            closePath();
        }
        restore();
    }

    // Loads the file before/after the loaded one, wrapping around: in the
    // Library list it was picked from or, if it came from elsewhere (the file
    // dialog, a preset), in its own folder by name. Files that don't look
    // valid are skipped.
    void stepStateFile(const char* key, bool next)
    {
        const auto it = stateValues.find(key);
        if (it == stateValues.end() || it->second.empty())
            return;

        const std::string loaded = it->second;
        const bool isNam = std::strcmp(key, kNamModelStateKey) == 0;
        const std::string wantedExt = isNam ? ".nam" : ".wav";

        std::vector<std::string> files;
        if (std::find(stepFiles.begin(), stepFiles.end(), loaded) != stepFiles.end())
        {
            files = stepFiles;
        }
        else
        {
            std::error_code ec;
            for (std::filesystem::directory_iterator dir(parentFolder(loaded), ec), end; !ec && dir != end; dir.increment(ec))
            {
                std::error_code fileEc;
                const std::string path = dir->path().string();
                if (comparablePath(dir->path().extension().string()) == wantedExt && dir->is_regular_file(fileEc) &&
                    dir->path().filename().string()[0] != '.')
                    files.push_back(path);
            }
            std::sort(files.begin(), files.end(), [](const std::string& a, const std::string& b) {
                return comparablePath(a) < comparablePath(b);
            });
        }

        const std::size_t count = files.size();
        std::size_t index = 0;
        while (index < count && comparablePath(files[index]) != comparablePath(loaded))
            ++index;
        if (index == count)
            return;

        for (std::size_t tries = 1; tries < count; ++tries)
        {
            index = (index + (next ? 1 : count - 1)) % count;
            if (isNam && readNamArchitecture(files[index]).empty())
                continue;
            setState(key, files[index].c_str());
            stateChanged(key, files[index].c_str()); // the standalone doesn't echo setState() back
            return;
        }
    }

    struct Tone3000Action
    {
        int id = 0;
        const char* label = "";
        float width = 130.0f;
        bool primary = false;
    };

    // Buttons for the current view state. Drawing and hit-testing both walk
    // this list, so the two can't disagree about which buttons exist.
    std::vector<Tone3000Action> tone3000Actions() const
    {
        using Phase = AmpForgeTone3000::Phase;
        std::vector<Tone3000Action> actions;

        if (tone3000Tab == 1)
        {
            actions.push_back({10, "Close", 110.0f, true});
            return actions;
        }

        switch (tone3000State.phase)
        {
        case Phase::Idle:
            if (tone3000State.signedIn)
                actions.push_back({1, "Sign out", 100.0f, false});
            actions.push_back({2, "Open TONE3000", 150.0f, true});
            break;
        case Phase::Starting:
        case Phase::LoadingTone:
            actions.push_back({3, "Cancel", 110.0f, false});
            break;
        case Phase::WaitingForBrowser:
            actions.push_back({3, "Cancel", 110.0f, false});
            actions.push_back({4, "Open page again", 150.0f, true});
            break;
        case Phase::ChoosingModel:
        case Phase::Downloading:
            actions.push_back({3, "Cancel", 110.0f, false});
            break;
        case Phase::Done:
            if (!tone3000State.tone.pageUrl.empty())
                actions.push_back({5, "Open on TONE3000", 150.0f, false});
            actions.push_back({6, "View in library", 130.0f, false});
            actions.push_back({7, "Done", 100.0f, true});
            break;
        case Phase::Error:
            actions.push_back({8, "Close", 100.0f, false});
            if (tone3000State.errorKind != AmpForgeTone3000::ErrorKind::NotConfigured)
                actions.push_back({9, "Try again", 130.0f, true});
            break;
        }
        return actions;
    }

    // Lays a button list out right-to-left from the dialog's right edge.
    std::vector<float> tone3000ActionXs(const std::vector<Tone3000Action>& actions) const
    {
        const Tone3000Geom g = tone3000Geom();
        std::vector<float> xs(actions.size(), 0.0f);
        float cursor = g.boxX + kTone3000BoxW - 22.0f;
        for (int i = static_cast<int>(actions.size()) - 1; i >= 0; --i)
        {
            cursor -= actions[static_cast<std::size_t>(i)].width;
            xs[static_cast<std::size_t>(i)] = cursor;
            cursor -= 10.0f;
        }
        return xs;
    }

    void drawTone3000Modal(float width, float height)
    {
        if (!tone3000Open)
            return;

        const Tone3000Geom g = tone3000Geom();

        beginPath();
        rect(0.0f, 0.0f, width, height);
        fillColor(kColorModalOverlay.withAlpha(0.6f));
        fill();
        closePath();

        beginPath();
        rect(g.boxX - 30.0f, g.boxY - 20.0f, kTone3000BoxW + 60.0f, kTone3000BoxH + 60.0f);
        fillPaint(boxGradient(g.boxX, g.boxY + 6.0f, kTone3000BoxW, kTone3000BoxH, 10.0f, 22.0f,
                              Color(0, 0, 0, 0.6f), Color(0, 0, 0, 0.0f)));
        fill();
        closePath();

        beginPath();
        roundedRect(g.boxX, g.boxY, kTone3000BoxW, kTone3000BoxH, 10.0f);
        fillPaint(linearGradient(g.boxX, g.boxY, g.boxX, g.boxY + kTone3000BoxH,
                                 Color(38, 38, 46), kColorModalBox));
        fill();
        closePath();
        beginPath();
        roundedRect(g.boxX, g.boxY, kTone3000BoxW, kTone3000BoxH, 10.0f);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, 0.08f));
        stroke();
        closePath();

        const bool myFiles = libraryFromCard && tone3000Tab == 1;

        // Header. The blue "TONE3000" is the one place this dialog uses the
        // integration's own accent instead of the app's, so it reads as a
        // different place rather than another AmpForge panel.
        fontSize(16.0f);
        fillColor(kColorTextPrimary);
        textAlign(ALIGN_LEFT | ALIGN_TOP);
        text(g.boxX + 22.0f, g.boxY + 16.0f, myFiles ? "My files" : "TONE3000", nullptr);

        fontSize(10.5f);
        fillColor(kColorTextMuted);
        text(g.boxX + 22.0f, g.boxY + 42.0f,
             myFiles ? "Double-click a file to load it."
                     : "NAM models and cabinet IRs, straight into the chain.", nullptr);

        drawTone3000Chip(g.browseTabX, g.tabY, g.tabW, g.tabH, "Browse", tone3000Tab == 0);
        drawTone3000Chip(g.libraryTabX, g.tabY, g.tabW, g.tabH, "Library", tone3000Tab == 1);

        beginPath();
        moveTo(g.boxX + 22.0f, g.boxY + 70.0f);
        lineTo(g.boxX + kTone3000BoxW - 22.0f, g.boxY + 70.0f);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, 0.07f));
        stroke();
        closePath();

        if (tone3000Tab == 0)
            drawTone3000BrowseTab(g);
        else
            drawTone3000LibraryTab(g);

        const std::vector<Tone3000Action> actions = tone3000Actions();
        const std::vector<float> xs = tone3000ActionXs(actions);
        for (std::size_t i = 0; i < actions.size(); ++i)
            drawButton(xs[i], g.footerY, actions[i].width, 32.0f, actions[i].label, actions[i].primary);
    }

    void drawTone3000BrowseTab(const Tone3000Geom& g)
    {
        using Phase = AmpForgeTone3000::Phase;
        const float contentX = g.boxX + 22.0f;
        const float contentW = kTone3000BoxW - 44.0f;

        switch (tone3000State.phase)
        {
        case Phase::Idle:
        {
            fontSize(12.5f);
            fillColor(kColorTextPrimary);
            textAlign(ALIGN_LEFT | ALIGN_TOP);

            std::string intro;
            if (!tone3000State.onboarded)
            {
                intro = tone3000IsNam()
                    ? "AmpForge opens tone3000.com in your browser, filtered to NAM models. "
                      "Pick a tone there - the model downloads into your library and loads into the NAM slot, "
                      "no file dialog needed."
                    : "AmpForge opens tone3000.com in your browser, filtered to IR files. "
                      "Pick a tone there - the IR downloads into your library and loads into the Cabinet slot, "
                      "no file dialog needed.";
            }
            else
            {
                intro = tone3000IsNam()
                    ? "Pick a NAM on tone3000.com - it lands in your library and loads into the NAM slot."
                    : "Pick an IR on tone3000.com - it lands in your library and loads into the Cabinet slot.";
            }

            fontSize(12.5f);
            const std::vector<std::string> wrapped = wrapTextLines(intro, contentW);
            drawWrappedText(contentX, g.bodyTop + 2.0f, wrapped, 16.0f);

            // Only shown the first time: it is the answer to "will this ask
            // for my password?" before the browser makes that obvious.
            if (!tone3000State.onboarded)
            {
                fontSize(11.0f);
                fillColor(kColorTextMuted);
                const std::vector<std::string> note = wrapTextLines(
                    "You sign in to TONE3000 once, in the browser. AmpForge never sees your password, "
                    "and the sign-in token stays on this machine.", contentW);
                drawWrappedText(contentX, g.bodyTop + 86.0f, note, 14.0f);
            }

            // Session line - green dot when signed in, muted otherwise.
            const float statusY = g.bodyTop + (tone3000State.onboarded ? 54.0f : 148.0f);
            beginPath();
            circle(contentX + 4.0f, statusY + 6.0f, 4.0f);
            fillColor(tone3000State.signedIn ? kColorOn : kColorTextMuted.withAlpha(0.6f));
            fill();
            closePath();

            fontSize(11.5f);
            fillColor(tone3000State.signedIn ? kColorTextPrimary : kColorTextMuted);
            std::string status = "Not signed in yet - TONE3000 asks in the browser the first time.";
            if (tone3000State.signedIn)
                status = tone3000State.account.empty() ? "Signed in to TONE3000."
                                                       : ("Signed in as " + tone3000State.account + ".");
            text(contentX + 14.0f, statusY, status.c_str(), nullptr);

            // Notes like "Cancelled. Nothing was changed." land here, so a
            // cancel is visibly acknowledged instead of the dialog silently
            // resetting to its intro.
            if (!tone3000State.status.empty())
            {
                fontSize(10.5f);
                fillColor(kColorTextMuted);
                text(contentX + 14.0f, statusY + 20.0f, tone3000State.status.c_str(), nullptr);
            }

            // The terms this integration is built around, said plainly.
            fontSize(10.5f);
            fillColor(kColorTextMuted.withAlpha(0.8f));
            std::string privacyText =
                "Only the tone you pick is downloaded, when you ask for it. Nothing is fetched in the background.";
            if (tone3000IsNam())
                privacyText += " The picker lists A2 models, TONE3000's current standard.";
            const std::vector<std::string> privacy = wrapTextLines(privacyText, contentW);
            // Anchored to the bottom of the body, above the button row: the
            // two wrapped lines occupy bodyBottom-44 .. bodyBottom-16.
            drawWrappedText(contentX, g.bodyBottom - 44.0f, privacy, 14.0f);
            break;
        }

        case Phase::Starting:
        case Phase::LoadingTone:
        {
            const float cx = g.boxX + kTone3000BoxW * 0.5f;
            drawTone3000Spinner(cx, g.bodyTop + 70.0f, 17.0f);

            fontSize(13.0f);
            fillColor(kColorTextPrimary);
            textAlign(ALIGN_CENTER | ALIGN_TOP);
            text(cx, g.bodyTop + 112.0f, tone3000State.status.c_str(), nullptr);
            break;
        }

        case Phase::WaitingForBrowser:
        {
            const float cx = g.boxX + kTone3000BoxW * 0.5f;
            drawTone3000Spinner(cx, g.bodyTop + 58.0f, 17.0f);

            fontSize(13.5f);
            fillColor(kColorTextPrimary);
            textAlign(ALIGN_CENTER | ALIGN_TOP);
            text(cx, g.bodyTop + 100.0f, tone3000State.status.c_str(), nullptr);

            fontSize(11.0f);
            fillColor(kColorTextMuted);
            text(cx, g.bodyTop + 126.0f, "Finish in your browser - this window updates on its own.", nullptr);
            text(cx, g.bodyTop + 148.0f, "Closed the tab by mistake? Use \"Open page again\".", nullptr);
            break;
        }

        case Phase::ChoosingModel:
        {
            fontSize(12.5f);
            fillColor(kColorTextPrimary);
            textAlign(ALIGN_LEFT | ALIGN_TOP);
            std::string title = tone3000State.tone.title.empty() ? "This tone" : tone3000State.tone.title;
            text(contentX, g.bodyTop, truncateToFit(title, contentW).c_str(), nullptr);

            fontSize(10.5f);
            fillColor(kColorTextMuted);
            std::string sub = tone3000State.tone.creator;
            if (sub.empty())
                sub = "Choose which model to load:";
            else
                sub += " - choose which model to load:";
            text(contentX, g.bodyTop + 18.0f, truncateToFit(sub, contentW).c_str(), nullptr);

            const float listTop = g.bodyTop + 40.0f;
            const float listH = g.bodyBottom - listTop;
            const int count = static_cast<int>(tone3000State.tone.models.size());
            const int visible = std::max(1, static_cast<int>(listH / kTone3000RowH));
            const float maxScroll = std::max(0.0f, static_cast<float>(count) * kTone3000RowH - listH);
            tone3000ModelScroll = std::max(0.0f, std::min(tone3000ModelScroll, maxScroll));

            save();
            scissor(g.listX, listTop, contentW, listH);
            for (int i = 0; i < count; ++i)
            {
                const float rowY = listTop + static_cast<float>(i) * kTone3000RowH - tone3000ModelScroll;
                if (rowY + kTone3000RowH < listTop || rowY > listTop + listH)
                    continue;

                const AmpForgeTone3000::ModelEntry& model = tone3000State.tone.models[static_cast<std::size_t>(i)];

                beginPath();
                roundedRect(g.listX, rowY + 1.0f, contentW, kTone3000RowH - 4.0f, 6.0f);
                fillColor(Color(255, 255, 255, 0.045f));
                fill();
                closePath();

                fontSize(12.5f);
                fillColor(kColorTextPrimary);
                textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
                text(g.listX + 12.0f, rowY + 16.0f, truncateToFit(model.name, contentW - 110.0f).c_str(), nullptr);

                std::string meta;
                if (!model.architecture.empty())
                    meta += model.architecture;
                if (!model.size.empty())
                    meta += (meta.empty() ? "" : "  -  ") + model.size;
                if (meta.empty())
                    meta = "NAM model";

                fontSize(10.5f);
                fillColor(kColorTextMuted);
                text(g.listX + 12.0f, rowY + 32.0f, meta.c_str(), nullptr);

                fontSize(11.0f);
                fillColor(kColorButtonAccent);
                textAlign(ALIGN_RIGHT | ALIGN_MIDDLE);
                text(g.listX + contentW - 12.0f, rowY + kTone3000RowH * 0.5f - 1.0f, "Load", nullptr);
            }
            restore();

            if (maxScroll > 0.0f)
            {
                const float thumbH = std::max(20.0f, listH * (listH / (listH + maxScroll)));
                const float thumbY = listTop + (listH - thumbH) * (tone3000ModelScroll / maxScroll);
                beginPath();
                roundedRect(g.listX + contentW - 3.0f, thumbY, 3.0f, thumbH, 1.5f);
                fillColor(kColorScrollbar);
                fill();
                closePath();
            }

            (void)visible;
            break;
        }

        case Phase::Downloading:
        {
            fontSize(12.5f);
            fillColor(kColorTextPrimary);
            textAlign(ALIGN_LEFT | ALIGN_TOP);
            const std::string title = tone3000State.tone.title.empty() ? "Downloading" : tone3000State.tone.title;
            text(contentX, g.bodyTop, truncateToFit(title, contentW).c_str(), nullptr);

            fontSize(10.5f);
            fillColor(kColorTextMuted);
            std::string sub = tone3000State.tone.creator;
            if (tone3000State.chosenModel >= 0 &&
                tone3000State.chosenModel < static_cast<int>(tone3000State.tone.models.size()))
            {
                const std::string& modelName =
                    tone3000State.tone.models[static_cast<std::size_t>(tone3000State.chosenModel)].name;
                sub += (sub.empty() ? "" : " - ") + modelName;
            }
            text(contentX, g.bodyTop + 18.0f, truncateToFit(sub, contentW).c_str(), nullptr);

            // Indeterminate bar: the API doesn't hand out a Content-Length in
            // the model payload, so the honest thing is movement plus the
            // bytes actually written (from the download watcher).
            const float trackY = g.bodyTop + 84.0f;
            beginPath();
            roundedRect(contentX, trackY, contentW, 8.0f, 4.0f);
            fillColor(kColorKnobTrack);
            fill();
            closePath();

            const float seconds = std::chrono::duration<float>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            const float segmentW = contentW * 0.28f;
            const float travel = std::fmod(seconds * 0.55f, 1.0f);
            beginPath();
            roundedRect(contentX + travel * (contentW - segmentW), trackY, segmentW, 8.0f, 4.0f);
            fillColor(kColorButtonAccent.withAlpha(0.85f));
            fill();
            closePath();

            char bytesText[64];
            if (tone3000State.downloadedBytes > 0)
                std::snprintf(bytesText, sizeof(bytesText), "%.1f MB so far",
                              static_cast<double>(tone3000State.downloadedBytes) / (1024.0 * 1024.0));
            else
                std::snprintf(bytesText, sizeof(bytesText), "Starting download...");

            fontSize(10.5f);
            fillColor(kColorTextMuted);
            textAlign(ALIGN_CENTER | ALIGN_TOP);
            text(g.boxX + kTone3000BoxW * 0.5f, trackY + 18.0f, bytesText, nullptr);
            break;
        }

        case Phase::Done:
        {
            const float cx = g.boxX + kTone3000BoxW * 0.5f;

            // Success check with a soft halo - the first thing the eye
            // should hit after the dialog changes from "Downloading" to
            // "Done". Bigger than the old 20px ring so the state change is
            // unmistakable even if the dialog was in the background.
            beginPath();
            circle(cx, g.bodyTop + 40.0f, 30.0f);
            fillPaint(radialGradient(cx, g.bodyTop + 40.0f, 10.0f, 30.0f,
                                     kColorOn.withAlpha(0.22f), kColorOn.withAlpha(0.0f)));
            fill();
            closePath();
            beginPath();
            circle(cx, g.bodyTop + 40.0f, 21.0f);
            fillPaint(linearGradient(cx, g.bodyTop + 19.0f, cx, g.bodyTop + 61.0f,
                                      kColorOn.withAlpha(0.30f), kColorOn.withAlpha(0.12f)));
            fill();
            closePath();
            beginPath();
            circle(cx, g.bodyTop + 40.0f, 21.0f);
            strokeWidth(1.5f);
            strokeColor(kColorOn.withAlpha(0.85f));
            stroke();
            closePath();
            lineCap(ROUND);
            beginPath();
            moveTo(cx - 8.5f, g.bodyTop + 40.5f);
            lineTo(cx - 2.5f, g.bodyTop + 46.5f);
            lineTo(cx + 9.0f, g.bodyTop + 33.5f);
            strokeWidth(2.8f);
            strokeColor(Color(kColorOn, Color(255, 255, 255), 0.25f));
            stroke();
            closePath();
            lineCap(BUTT);

            const std::string heading = tone3000State.status.empty()
                ? std::string("Download complete.")
                : tone3000State.status;
            fontSize(16.0f);
            fillColor(Color(kColorOn, Color(255, 255, 255), 0.18f));
            textAlign(ALIGN_CENTER | ALIGN_MIDDLE);
            text(cx, g.bodyTop + 80.0f, heading.c_str(), nullptr);

            // Say plainly that this was not just a download - the model/IR
            // is already live in the chain. This is the sentence that
            // answers "did anything actually happen?".
            const std::string activeLine = std::string("Now active in the ") + tone3000SlotName() +
                                           " slot - no extra step needed.";
            fontSize(11.0f);
            fillColor(kColorTextMuted);
            text(cx, g.bodyTop + 102.0f, truncateToFit(activeLine, contentW).c_str(), nullptr);

            // Receipt card: tone, model and the saved file grouped in one
            // quiet panel so the result looks finished rather than like a
            // few loose lines floating in the dialog.
            const float panelX = g.boxX + 40.0f;
            const float panelW = kTone3000BoxW - 80.0f;
            const float panelY = g.bodyTop + 124.0f;
            const float panelH = g.bodyBottom - 16.0f - panelY;
            beginPath();
            roundedRect(panelX, panelY, panelW, panelH, 10.0f);
            fillPaint(linearGradient(panelX, panelY, panelX, panelY + panelH,
                                      Color(255, 255, 255, 0.045f), Color(0, 0, 0, 0.10f)));
            fill();
            closePath();
            beginPath();
            roundedRect(panelX, panelY, panelW, panelH, 10.0f);
            strokeWidth(1.0f);
            strokeColor(kColorOn.withAlpha(0.22f));
            stroke();
            closePath();

            const float innerX = panelX + 18.0f;
            const float innerW = panelW - 36.0f;
            const float innerCx = panelX + panelW * 0.5f;

            const std::string title = tone3000State.tone.title.empty()
                ? std::string("Downloaded model")
                : tone3000State.tone.title;
            fontSize(13.0f);
            fillColor(kColorTextPrimary);
            textAlign(ALIGN_CENTER | ALIGN_MIDDLE);
            text(innerCx, panelY + 24.0f, truncateToFit(title, innerW).c_str(), nullptr);

            float nextY = panelY + 48.0f;
            if (!tone3000State.tone.creator.empty())
            {
                fontSize(10.5f);
                fillColor(kColorTextMuted);
                text(innerCx, panelY + 43.0f, truncateToFit(tone3000State.tone.creator, innerW).c_str(), nullptr);
                nextY = panelY + 57.0f;
            }

            std::string modelName;
            if (tone3000State.chosenModel >= 0 &&
                tone3000State.chosenModel < static_cast<int>(tone3000State.tone.models.size()))
                modelName = tone3000State.tone.models[static_cast<std::size_t>(tone3000State.chosenModel)].name;
            if (!modelName.empty())
            {
                fontSize(10.5f);
                fillColor(kColorTextMuted);
                textAlign(ALIGN_CENTER | ALIGN_MIDDLE);
                text(innerCx, nextY, truncateToFit(modelName, innerW).c_str(), nullptr);
                nextY += 16.0f;
            }

            // Divider, then the saved-file caption + filename.
            const float dividerY = std::max(nextY + 6.0f, panelY + panelH - 62.0f);
            beginPath();
            moveTo(innerX, dividerY);
            lineTo(innerX + innerW, dividerY);
            strokeWidth(1.0f);
            strokeColor(Color(255, 255, 255, 0.07f));
            stroke();
            closePath();

            const std::string savedName = std::filesystem::path(tone3000State.savedPath).filename().string();
            fontSize(9.5f);
            fillColor(kColorTextMuted.withAlpha(0.85f));
            textAlign(ALIGN_CENTER | ALIGN_MIDDLE);
            textLetterSpacing(0.6f);
            text(innerCx, dividerY + 16.0f, "SAVED TO YOUR LIBRARY", nullptr);
            textLetterSpacing(0.0f);

            fontSize(11.5f);
            fillColor(kColorTextPrimary);
            text(innerCx, dividerY + 35.0f, truncateToFit(savedName, innerW).c_str(), nullptr);
            break;
        }

        case Phase::Error:
        {
            fontSize(14.0f);
            fillColor(kColorRemove);
            textAlign(ALIGN_LEFT | ALIGN_TOP);
            text(contentX, g.bodyTop, "Something went wrong", nullptr);

            fontSize(11.5f);
            fillColor(kColorTextPrimary);
            const std::vector<std::string> wrapped = wrapTextLines(tone3000State.error, contentW);
            drawWrappedText(contentX, g.bodyTop + 28.0f, wrapped, 15.0f);
            break;
        }
        }
    }

    void drawTone3000LibraryTab(const Tone3000Geom& g)
    {
        const float contentX = g.boxX + 22.0f;

        // Filter chips + the folder shortcut.
        // "My files" only lists NAM files, so adding a folder takes the place
        // of the type filter there.
        if (showAddFolderButton())
        {
            drawButton(contentX, g.bodyTop, kAddFolderButtonW, 26.0f, "+ Add folder", tone3000Library.empty());
        }
        else
        {
            drawTone3000Chip(contentX, g.bodyTop, 58.0f, 26.0f, "All", tone3000LibraryFilter == 0);
            drawTone3000Chip(contentX + 66.0f, g.bodyTop, 58.0f, 26.0f, "NAM", tone3000LibraryFilter == 1);
            drawTone3000Chip(contentX + 132.0f, g.bodyTop, 58.0f, 26.0f, "IR", tone3000LibraryFilter == 2);
        }
        const std::string folderLabel = libraryFolder.empty()
            ? "All folders" : std::filesystem::path(libraryFolder).filename().string();
        fontSize(11.5f);
        drawTone3000Chip(contentX + kLibraryFolderChipX, g.bodyTop, kLibraryFolderChipW, 26.0f,
                         ("Folder: " + truncateToFit(folderLabel, kLibraryFolderChipW - 80.0f) + "  v").c_str(),
                         libraryFolderListOpen || !libraryFolder.empty());
        drawTone3000Chip(contentX + kLibrarySubfoldersX, g.bodyTop, kLibrarySubfoldersW, 26.0f, "Subfolders",
                         librarySubfolders);
        drawButton(g.boxX + kTone3000BoxW - 22.0f - 116.0f, g.bodyTop, 116.0f, 26.0f, "Open folder", false);

        const std::vector<int> filtered = tone3000FilteredIndices();
        const float maxScroll = std::max(0.0f, static_cast<float>(libraryRowCount()) * kTone3000RowH - g.listH);
        tone3000LibraryScroll = std::max(0.0f, std::min(tone3000LibraryScroll, maxScroll));

        // --- list
        if (libraryFolderListOpen)
        {
            drawLibraryFolderRows(g);
        }
        else if (filtered.empty())
        {
            fontSize(11.5f);
            fillColor(kColorTextMuted);
            textAlign(ALIGN_LEFT | ALIGN_TOP);
            if (tone3000Library.empty() && showAddFolderButton())
            {
                const std::vector<std::string> emptyLines = wrapTextLines(
                    "Press \"+ Add folder\" and choose where you keep your .nam files. "
                    "AmpForge remembers it.", g.listW - 8.0f);
                drawWrappedText(g.listX + 4.0f, g.listY + 24.0f, emptyLines, 16.0f);
            }
            else if (tone3000Library.empty())
            {
                const std::vector<std::string> emptyLines = wrapTextLines(
#if defined(__APPLE__)
                    "No models or IRs found yet. Browse TONE3000 to add one, or pick the folder "
                    "with your .nam files in Folder > Add folder.",
#else
                    "No models or IRs found yet. Browse TONE3000 to add one, or keep .nam files "
                    "in Desktop, Documents, Downloads or Music - they show up here automatically.",
#endif
                    g.listW - 8.0f);
                drawWrappedText(g.listX + 4.0f, g.listY + 24.0f, emptyLines, 16.0f);
            }
            else
            {
                text(g.listX + 4.0f, g.listY + 24.0f, "No files match this filter.", nullptr);
            }
        }
        else
        {
            save();
            scissor(g.listX, g.listY, g.listW, g.listH);
            for (std::size_t row = 0; row < filtered.size(); ++row)
            {
                const int libraryIndex = filtered[row];
                const float rowY = g.listY + static_cast<float>(row) * kTone3000RowH - tone3000LibraryScroll;
                if (rowY + kTone3000RowH < g.listY || rowY > g.listY + g.listH)
                    continue;

                const AmpForgeTone3000::LibraryEntry& entry = tone3000Library[static_cast<std::size_t>(libraryIndex)];
                const bool selected = (tone3000Selected == libraryIndex);

                beginPath();
                roundedRect(g.listX, rowY + 1.0f, g.listW, kTone3000RowH - 4.0f, 6.0f);
                fillColor(selected ? kColorButtonAccent.withAlpha(0.16f) : Color(255, 255, 255, 0.04f));
                fill();
                closePath();
                if (selected)
                {
                    beginPath();
                    roundedRect(g.listX, rowY + 1.0f, g.listW, kTone3000RowH - 4.0f, 6.0f);
                    strokeWidth(1.0f);
                    strokeColor(kColorButtonAccent.withAlpha(0.55f));
                    stroke();
                    closePath();
                }

                fontSize(12.0f);
                fillColor(kColorTextPrimary);
                textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
                text(g.listX + 10.0f, rowY + 15.0f, truncateToFit(entry.title, g.listW - 52.0f).c_str(), nullptr);

                std::string meta;
                if (entry.local)
                    meta = "On this PC";
                else if (entry.kind == AmpForgeTone3000::AssetKind::Nam)
                    meta = "NAM";
                else
                    meta = "IR";
                if (!entry.architecture.empty())
                    meta += "  -  " + entry.architecture;
                if (!entry.creator.empty())
                    meta += "  -  " + entry.creator;

                fontSize(10.0f);
                fillColor(kColorTextMuted);
                text(g.listX + 10.0f, rowY + 31.0f, truncateToFit(meta, g.listW - 20.0f).c_str(), nullptr);
            }
            restore();

            // Thin scroll indicator, same language as the rack's.
            if (maxScroll > 0.0f)
            {
                const float thumbH = std::max(24.0f, g.listH * (g.listH / (g.listH + maxScroll)));
                const float thumbY = g.listY + (g.listH - thumbH) * (tone3000LibraryScroll / maxScroll);
                beginPath();
                roundedRect(g.listX + g.listW - 3.0f, thumbY, 3.0f, thumbH, 1.5f);
                fillColor(kColorScrollbar);
                fill();
                closePath();
            }
        }

        // --- details pane
        beginPath();
        roundedRect(g.detailX, g.listY, g.detailW, g.listH, 8.0f);
        fillColor(Color(255, 255, 255, 0.025f));
        fill();
        closePath();
        beginPath();
        roundedRect(g.detailX, g.listY, g.detailW, g.listH, 8.0f);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, 0.06f));
        stroke();
        closePath();

        const float pad = 14.0f;
        const float textX = g.detailX + pad;
        const float textW = g.detailW - pad * 2.0f;

        if (tone3000Selected < 0 || tone3000Selected >= static_cast<int>(tone3000Library.size()))
        {
            fontSize(11.5f);
            fillColor(kColorTextMuted);
            textAlign(ALIGN_LEFT | ALIGN_TOP);
            const std::vector<std::string> placeholder = tone3000Library.empty()
                ? wrapTextLines("Downloaded models, IRs and your own .nam files show up here, "
                                "with their details.", textW)
                : wrapTextLines("Select a file to see its details.", textW);
            drawWrappedText(textX, g.listY + 20.0f, placeholder, 16.0f);
            return;
        }

        const AmpForgeTone3000::LibraryEntry& entry = tone3000Library[static_cast<std::size_t>(tone3000Selected)];

        float y = g.listY + 16.0f;

        fontSize(12.5f);
        fillColor(kColorTextPrimary);
        textAlign(ALIGN_LEFT | ALIGN_TOP);
        const std::vector<std::string> titleLines = wrapTextLines(entry.title, textW);
        drawWrappedText(textX, y, titleLines, 16.0f);
        y += 2.0f + 16.0f * static_cast<float>(titleLines.size());

        if (!entry.creator.empty())
        {
            fontSize(10.5f);
            fillColor(kColorTextMuted);
            text(textX, y, truncateToFit(entry.creator, textW).c_str(), nullptr);
            y += 15.0f;
        }
        y += 6.0f;

        const auto detailRow = [&](const char* label, const std::string& value) {
            if (value.empty())
                return;
            fontSize(10.0f);
            fillColor(kColorTextMuted);
            textAlign(ALIGN_LEFT | ALIGN_TOP);
            text(textX, y, label, nullptr);
            fontSize(10.5f);
            fillColor(kColorTextPrimary);
            textAlign(ALIGN_RIGHT | ALIGN_TOP);
            text(g.detailX + g.detailW - pad, y, truncateToFit(value, textW - 74.0f).c_str(), nullptr);
            y += 17.0f;
        };

        std::string architecture = entry.architecture;
        if (architecture.empty())
            architecture = entry.kind == AmpForgeTone3000::AssetKind::Nam ? "Unknown" : "IR";

        detailRow("Architecture", architecture);
        if (entry.sampleRate > 0)
            detailRow("Sample rate", std::to_string(entry.sampleRate) + " Hz");
        if (entry.bytes > 0)
        {
            char sizeText[32];
            if (entry.bytes >= 1024LL * 1024LL)
                std::snprintf(sizeText, sizeof(sizeText), "%.1f MB", static_cast<double>(entry.bytes) / (1024.0 * 1024.0));
            else
                std::snprintf(sizeText, sizeof(sizeText), "%.0f KB", static_cast<double>(entry.bytes) / 1024.0);
            detailRow("File size", sizeText);
        }
        detailRow("Source", entry.local ? "On this PC" : "TONE3000");
        if (!entry.namModeledBy.empty())
            detailRow("Modeled by", entry.namModeledBy);
        if (!entry.namGear.empty())
            detailRow("Gear", entry.namGear);
        if (!entry.namToneType.empty())
            detailRow("Tone type", entry.namToneType);
        if (!entry.addedAt.empty())
            detailRow(entry.local ? "Modified" : "Added", entry.addedAt);

        detailRow("File", std::filesystem::path(entry.path).filename().string());

        if (!entry.modelName.empty() && entry.modelName != entry.title)
        {
            fontSize(10.0f);
            fillColor(kColorTextMuted);
            textAlign(ALIGN_LEFT | ALIGN_TOP);
            text(textX, y + 2.0f, truncateToFit("Model: " + entry.modelName, textW).c_str(), nullptr);
        }

        // Actions pinned to the bottom of the pane.
        const float buttonH = 30.0f;
        const float loadY = g.listY + g.listH - pad - buttonH;
        const float pageY = loadY - 8.0f - buttonH;

        if (!entry.pageUrl.empty())
        {
            drawButton(textX, pageY, textW, buttonH, "Open on TONE3000", false);
        }

        drawButton(textX, loadY, textW, buttonH,
                   entry.kind == AmpForgeTone3000::AssetKind::Nam ? "Load into NAM" : "Load into Cabinet", true);

        if (!tone3000DetailsNote.empty())
        {
            fontSize(10.0f);
            fillColor(kColorOn);
            textAlign(ALIGN_LEFT | ALIGN_BOTTOM);
            text(textX, pageY - 8.0f, tone3000DetailsNote.c_str(), nullptr);
        }
    }

    void loadLibraryEntry(const AmpForgeTone3000::LibraryEntry& entry)
    {
        // The library's "load" is the same state write the
        // download path ends with, so both routes into a slot
        // behave identically (including the plugin's own
        // "keep the old model if this one fails to parse").
        // stateChanged() is called locally for the same reason as
        // the Done handler in uiIdle(): JACK standalone doesn't
        // echo UI setState() back, and the card + sidebar must
        // reflect the newly loaded file immediately.
        const char* stateKey = (entry.kind == AmpForgeTone3000::AssetKind::Nam)
                                   ? kNamModelStateKey
                                   : kCabinetIRStateKey;
        stepFiles.clear();
        for (const int index : tone3000FilteredIndices())
            if (tone3000Library[static_cast<std::size_t>(index)].kind == entry.kind)
                stepFiles.push_back(tone3000Library[static_cast<std::size_t>(index)].path);
        setState(stateKey, entry.path.c_str());
        stateChanged(stateKey, entry.path.c_str());
        tone3000DetailsNote = entry.kind == AmpForgeTone3000::AssetKind::Nam
            ? "Loaded into the NAM slot."
            : "Loaded into the Cabinet slot.";
        repaint();
    }

    void handleTone3000Click(float mx, float my)
    {
        const Tone3000Geom g = tone3000Geom();

        const auto inRect = [&](float x, float y, float w, float h) {
            return mx >= x && mx <= x + w && my >= y && my <= y + h;
        };

        // Backdrop click closes, same as the update dialog.
        if (!inRect(g.boxX, g.boxY, kTone3000BoxW, kTone3000BoxH))
        {
            closeTone3000();
            return;
        }

        if (inRect(g.browseTabX, g.tabY, g.tabW, g.tabH))
        {
            tone3000Tab = 0;
            repaint();
            return;
        }
        if (inRect(g.libraryTabX, g.tabY, g.tabW, g.tabH))
        {
            tone3000Tab = 1;
            refreshTone3000Library();
            repaint();
            return;
        }

        if (tone3000Tab == 1)
        {
            const float contentX = g.boxX + 22.0f;

            if (showAddFolderButton())
            {
                if (inRect(contentX, g.bodyTop, kAddFolderButtonW, 26.0f))
                {
                    startAddFolder();
                    return;
                }
            }
            else
            {
                if (inRect(contentX, g.bodyTop, 58.0f, 26.0f)) { tone3000LibraryFilter = 0; repaint(); return; }
                if (inRect(contentX + 66.0f, g.bodyTop, 58.0f, 26.0f)) { tone3000LibraryFilter = 1; repaint(); return; }
                if (inRect(contentX + 132.0f, g.bodyTop, 58.0f, 26.0f)) { tone3000LibraryFilter = 2; repaint(); return; }
            }

            if (inRect(contentX + kLibrarySubfoldersX, g.bodyTop, kLibrarySubfoldersW, 26.0f))
            {
                librarySubfolders = !librarySubfolders;
                repaint();
                return;
            }

            if (inRect(contentX + kLibraryFolderChipX, g.bodyTop, kLibraryFolderChipW, 26.0f))
            {
                libraryFolderListOpen = !libraryFolderListOpen;
                tone3000LibraryScroll = 0.0f;
                repaint();
                return;
            }

            if (inRect(g.boxX + kTone3000BoxW - 22.0f - 116.0f, g.bodyTop, 116.0f, 26.0f))
            {
                // With a row selected, "Open folder" reveals *that* file's
                // own folder - for a NAM already on the PC that's wherever the
                // user keeps it (e.g. Desktop\NAM TONLARI), not the TONE3000
                // download folder, which would just be confusing. With nothing
                // selected it falls back to the TONE3000 folder for the active
                // filter, so "All" still has a predictable meaning (NAM first).
                if (tone3000Selected >= 0 && tone3000Selected < static_cast<int>(tone3000Library.size()))
                {
                    const std::filesystem::path parent =
                        std::filesystem::path(tone3000Library[static_cast<std::size_t>(tone3000Selected)].path).parent_path();
                    if (!parent.empty())
                    {
                        AmpForgeTone3000::Client::openFolderPath(parent.string());
                        return;
                    }
                }
                AmpForgeTone3000::AssetKind folderKind =
                    (tone3000LibraryFilter == 2) ? AmpForgeTone3000::AssetKind::Ir
                                                 : AmpForgeTone3000::AssetKind::Nam;
                AmpForgeTone3000::Client::openLibraryFolder(folderKind);
                return;
            }

            // List rows.
            if (inRect(g.listX, g.listY, g.listW, g.listH))
            {
                const int row = static_cast<int>((my - g.listY + tone3000LibraryScroll) / kTone3000RowH);
                if (row < 0 || row >= static_cast<int>(libraryRowCount()))
                    return;

                if (libraryFolderListOpen)
                {
                    const std::size_t folderRow = static_cast<std::size_t>(row);
                    if (folderRow < allFoldersRow())
                    {
                        startAddFolder();
                        return;
                    }
                    libraryFolder = (folderRow == allFoldersRow())
                        ? std::string() : libraryFolders()[folderRow - allFoldersRow() - 1].first;
                    libraryFolderListOpen = false;
                    tone3000Selected = -1;
                    tone3000LibraryScroll = 0.0f;
                    repaint();
                    return;
                }

                const int clicked = tone3000FilteredIndices()[static_cast<std::size_t>(row)];
                const auto now = std::chrono::steady_clock::now();
                const bool doubleClick = clicked == tone3000Selected &&
                    std::chrono::duration<double, std::milli>(now - libraryClickTime).count() <= kKnobDoubleClickMs;
                libraryClickTime = now;
                tone3000Selected = clicked;
                tone3000DetailsNote.clear();
                if (doubleClick)
                    loadLibraryEntry(tone3000Library[static_cast<std::size_t>(clicked)]);
                repaint();
                return;
            }

            // Details actions.
            if (tone3000Selected >= 0 && tone3000Selected < static_cast<int>(tone3000Library.size()))
            {
                const AmpForgeTone3000::LibraryEntry& entry =
                    tone3000Library[static_cast<std::size_t>(tone3000Selected)];
                const float pad = 14.0f;
                const float textX = g.detailX + pad;
                const float textW = g.detailW - pad * 2.0f;
                const float buttonH = 30.0f;
                const float loadY = g.listY + g.listH - pad - buttonH;
                const float pageY = loadY - 8.0f - buttonH;

                if (!entry.pageUrl.empty() && inRect(textX, pageY, textW, buttonH))
                {
                    AmpForgeTone3000::Client::openUrl(entry.pageUrl);
                    return;
                }
                if (inRect(textX, loadY, textW, buttonH))
                {
                    loadLibraryEntry(entry);
                    return;
                }
            }
        }
        else if (tone3000State.phase == AmpForgeTone3000::Phase::ChoosingModel)
        {
            const float contentX = g.boxX + 22.0f;
            const float contentW = kTone3000BoxW - 44.0f;
            const float listTop = g.bodyTop + 40.0f;
            const float listH = g.bodyBottom - listTop;
            if (inRect(g.listX, listTop, contentW, listH))
            {
                const int row = static_cast<int>((my - listTop + tone3000ModelScroll) / kTone3000RowH);
                const int count = static_cast<int>(tone3000State.tone.models.size());
                if (row >= 0 && row < count)
                {
                    tone3000Client.chooseModel(row);
                    repaint();
                    return;
                }
            }
        }

        // Footer buttons.
        const std::vector<Tone3000Action> actions = tone3000Actions();
        const std::vector<float> xs = tone3000ActionXs(actions);
        for (std::size_t i = 0; i < actions.size(); ++i)
        {
            if (!inRect(xs[i], g.footerY, actions[i].width, 32.0f))
                continue;

            switch (actions[i].id)
            {
            case 1: // Sign out
                tone3000Client.signOut();
                tone3000State = tone3000Client.snapshot();
                tone3000SeenRevision = tone3000State.revision;
                repaint();
                return;
            case 2: // Open TONE3000
                startTone3000Flow();
                return;
            case 3: // Cancel
                tone3000Client.cancel();
                repaint();
                return;
            case 4: // Open page again
                tone3000Client.reopenBrowser();
                return;
            case 5: // Open on TONE3000
                AmpForgeTone3000::Client::openUrl(tone3000State.tone.pageUrl);
                return;
            case 6: // View in library
                tone3000Tab = 1;
                // Same reasoning as openTone3000ForPath(): the point is to
                // land on the file that was just saved, whatever filter was
                // active before.
                tone3000LibraryFilter = 0;
                libraryFolder.clear();
                refreshTone3000Library();
                tone3000Selected = -1;
                for (std::size_t k = 0; k < tone3000Library.size(); ++k)
                {
                    if (comparablePath(tone3000Library[k].path) ==
                        comparablePath(tone3000State.savedPath))
                        tone3000Selected = static_cast<int>(k);
                }
                repaint();
                return;
            case 7: // Done
            case 8: // Close
            case 10:
                closeTone3000();
                return;
            case 9: // Try again
                startTone3000Flow();
                return;
            default:
                break;
            }
        }
    }

    // Full-screen overlay shown while the Tuner is engaged (kParamTunerOn) -
    // a big note name, a +-50 cent needle bar, and the raw Hz reading.
    // Closes on any click or Escape (see onMouse()/onKeyboard()'s gating),
    // there's nothing to type here so it doesn't need drawSaveModal's
    // input-field machinery.
    void drawTunerOverlay(float width, float height)
    {
        if (paramValues[kParamTunerOn] < 0.5f)
            return;

        beginPath();
        rect(0.0f, 0.0f, width, height);
        fillColor(kColorModalOverlay.withAlpha(0.82f));
        fill();
        closePath();

        const float freq = displayValues[kParamTunerFrequency];
        const bool hasSignal = freq > 1.0f;
        const NoteInfo note = hasSignal ? frequencyToNote(freq) : NoteInfo{ "-", 0, 0.0f };
        const bool inTune = hasSignal && std::fabs(note.cents) < 5.0f;

        const float cx = width * 0.5f;
        const float cy = height * 0.5f;

        char noteBuf[8];
        if (hasSignal)
            std::snprintf(noteBuf, sizeof(noteBuf), "%s%d", note.name, note.octave);
        else
            std::snprintf(noteBuf, sizeof(noteBuf), "--");

        fontSize(110.0f);
        fillColor(hasSignal ? (inTune ? kColorOn : kColorTextPrimary) : kColorTextMuted);
        textAlign(ALIGN_CENTER | ALIGN_MIDDLE);
        text(cx, cy - 70.0f, noteBuf, nullptr);

        // Cents bar: -50..+50, with a highlighted "in tune" zone in the
        // middle and a needle that only appears once a pitch is locked.
        const float barW = 340.0f, barH = 10.0f;
        const float barX = cx - barW * 0.5f, barY = cy + 20.0f;

        beginPath();
        roundedRect(barX, barY, barW, barH, barH * 0.5f);
        fillColor(kColorKnobTrack);
        fill();
        closePath();

        const float zoneW = barW * 0.1f; // +-5 cents
        beginPath();
        roundedRect(cx - zoneW * 0.5f, barY, zoneW, barH, barH * 0.5f);
        fillColor(kColorOn.withAlpha(0.35f));
        fill();
        closePath();

        beginPath();
        rect(cx - 1.0f, barY - 6.0f, 2.0f, barH + 12.0f);
        fillColor(Color(255, 255, 255, 0.25f));
        fill();
        closePath();

        if (hasSignal)
        {
            const float clampedCents = std::clamp(note.cents, -50.0f, 50.0f);
            const float needleX = cx + (clampedCents / 50.0f) * (barW * 0.5f);

            beginPath();
            circle(needleX, barY + barH * 0.5f, 9.0f);
            fillColor(inTune ? kColorOn : Color(230, 175, 60));
            fill();
            closePath();
            beginPath();
            circle(needleX, barY + barH * 0.5f, 9.0f);
            strokeWidth(1.5f);
            strokeColor(Color(0, 0, 0, 0.3f));
            stroke();
            closePath();
        }

        fontSize(15.0f);
        fillColor(kColorTextMuted);
        textAlign(ALIGN_CENTER | ALIGN_MIDDLE);
        char statusBuf[40];
        if (hasSignal)
            std::snprintf(statusBuf, sizeof(statusBuf), "%.1f Hz  %+.0f cents", freq, note.cents);
        else
            std::snprintf(statusBuf, sizeof(statusBuf), "Play a note...");
        text(cx, barY + 40.0f, statusBuf, nullptr);

        fontSize(12.0f);
        fillColor(kColorTextMuted.withAlpha(0.6f));
        text(cx, barY + 66.0f, "Click anywhere (or press Esc) to close", nullptr);
    }

    void drawPalette(float height)
    {
        const float paletteTop = kTopBarHeight + kControlBarHeight;

        beginPath();
        rect(0.0f, paletteTop, kPaletteWidth, height - paletteTop);
        fillPaint(linearGradient(0.0f, paletteTop, 0.0f, height, Color(28, 28, 34), Color(20, 20, 25)));
        fill();
        closePath();
        beginPath();
        rect(kPaletteWidth - 1.0f, paletteTop, 1.0f, height - paletteTop);
        fillColor(Color(255, 255, 255, 0.05f));
        fill();
        closePath();

        const float paletteVisibleBottom = height - kPaletteFooterH;

        save();
        // Clipped so a scrolled row can't visually draw over the top bar
        // above or the footer hint text below - same reasoning as
        // drawRack()'s own scissor around its card stack.
        scissor(0.0f, kRackTop, kPaletteWidth, paletteVisibleBottom - kRackTop);

        for (const PaletteRow& row : kPaletteRows)
        {
            const float itemY = row.y + paletteScrollOffset;
            if (itemY + row.height < kRackTop || itemY > paletteVisibleBottom)
                continue; // scrolled out of view - skip drawing it

            if (row.isHeader)
            {
                fontSize(10.5f);
                fillColor(kColorTextMuted.withAlpha(0.6f));
                textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
                text(12.0f, itemY + row.height * 0.5f, row.headerLabel, nullptr);
                continue;
            }

            const int i = row.pedalIndex;
            const Color& accent = kPedalDefs[i].accent;
            const bool isActive = paramValues[kPedalDefs[i].onParam] > 0.5f;
            const bool isBeingDragged = (i == paletteDraggingPedal && paletteDragMoved);

            if (isActive)
            {
                beginPath();
                rect(0.0f, itemY, kPaletteWidth, kPaletteItemH);
                fillPaint(radialGradient(22.0f, itemY + kPaletteItemH * 0.5f, 2.0f, 28.0f,
                                          accent.withAlpha(0.16f), accent.withAlpha(0.0f)));
                fill();
                closePath();

                // Translucent accent pill: a soft tinted plate, a hairline
                // accent border and a small accent rail on the left edge.
                // The old solid accent gradient forced dark text and turned
                // the palette into a stack of loud color bars; this keeps
                // the accent as a cue while the label stays light.
                beginPath();
                roundedRect(6.0f, itemY + 3.0f, kPaletteWidth - 12.0f, kPaletteItemH - 6.0f, 7.0f);
                fillPaint(linearGradient(6.0f, itemY + 3.0f, 6.0f, itemY + kPaletteItemH - 3.0f,
                                          accent.withAlpha(0.24f), accent.withAlpha(0.10f)));
                fill();
                closePath();
                beginPath();
                roundedRect(6.0f, itemY + 3.0f, kPaletteWidth - 12.0f, kPaletteItemH - 6.0f, 7.0f);
                strokeWidth(1.0f);
                strokeColor(accent.withAlpha(0.55f));
                stroke();
                closePath();
                beginPath();
                roundedRect(8.0f, itemY + kPaletteItemH * 0.5f - 8.0f, 3.0f, 16.0f, 1.5f);
                fillColor(accent);
                fill();
                closePath();
            }
            else if (lastMouseX >= 0.0f && lastMouseX < kPaletteWidth && lastMouseY >= itemY && lastMouseY < itemY + kPaletteItemH)
            {
                beginPath();
                roundedRect(6.0f, itemY + 3.0f, kPaletteWidth - 12.0f, kPaletteItemH - 6.0f, 6.0f);
                fillColor(Color(255, 255, 255, 0.05f));
                fill();
                closePath();
            }

            // The pedal's own stomp-icon glyph (same one the rack card's
            // header badge uses - see drawStompIcon()) instead of a plain
            // dot, so the palette reads as more than just a name list.
            drawStompIcon(24.0f, itemY + kPaletteItemH * 0.5f, kPedalDefs[i].icon,
                          isActive ? Color(accent, Color(255, 255, 255), 0.3f) : kColorOff, 1.0f);

            fontSize(14.0f);
            fillColor(isBeingDragged ? kColorTextMuted : (isActive ? kColorTextPrimary : kColorTextMuted));
            textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
            text(42.0f, itemY + kPaletteItemH * 0.5f, kPedalDefs[i].name, nullptr);
        }

        restore();

        // Scrollbar - same look/placement logic as the rack's own (see
        // drawRack()), just along the palette's right edge instead. The
        // geometry comes from paletteScrollbarGeom() so the drag
        // hit-test in onMouse() uses the exact same numbers.
        const ScrollbarGeom paletteBar = paletteScrollbarGeom();
        if (paletteBar.visible)
        {
            beginPath();
            roundedRect(paletteBar.x, paletteBar.trackY, kScrollbarW, paletteBar.trackH, 2.0f);
            fillColor(Color(255, 255, 255, 0.04f));
            fill();
            closePath();

            beginPath();
            roundedRect(paletteBar.x, paletteBar.thumbY, kScrollbarW, paletteBar.thumbH, 2.0f);
            fillColor(kColorScrollbar);
            fill();
            closePath();
        }

        fontSize(10.5f);
        fillColor(kColorTextMuted.withAlpha(0.85f));
        textAlign(ALIGN_LEFT | ALIGN_TOP);
        text(12.0f, height - 22.0f, "Click or drag a pedal into the rack", nullptr);
    }

    void drawPaletteDragGhost()
    {
        if (paletteDraggingPedal < 0 || !paletteDragMoved)
            return;

        const PedalDef& def = kPedalDefs[paletteDraggingPedal];
        const float ghostW = 130.0f, ghostH = 52.0f;
        const float gx = paletteDragCurrentX - ghostW * 0.5f;
        const float gy = paletteDragCurrentY - ghostH * 0.5f;

        beginPath();
        rect(gx - 16.0f, gy - 10.0f, ghostW + 32.0f, ghostH + 32.0f);
        fillPaint(boxGradient(gx, gy + 4.0f, ghostW, ghostH, 8.0f, 12.0f, Color(0, 0, 0, 0.5f), Color(0, 0, 0, 0.0f)));
        fill();
        closePath();

        // Dark tinted card with an accent rim and rail - the same language
        // as the active palette row and the card headers, so what follows
        // the cursor looks like a preview of where it will land.
        beginPath();
        roundedRect(gx, gy, ghostW, ghostH, 9.0f);
        fillPaint(linearGradient(gx, gy, gx, gy + ghostH,
                                  Color(def.accent, Color(32, 32, 40), 0.68f).withAlpha(0.96f),
                                  Color(def.accent, Color(20, 20, 26), 0.80f).withAlpha(0.96f)));
        fill();
        closePath();
        beginPath();
        roundedRect(gx, gy, ghostW, ghostH, 9.0f);
        strokeWidth(1.2f);
        strokeColor(Color(def.accent, Color(255, 255, 255), 0.2f).withAlpha(0.75f));
        stroke();
        closePath();
        beginPath();
        roundedRect(gx + 10.0f, gy + ghostH * 0.5f - 10.0f, 3.0f, 20.0f, 1.5f);
        fillColor(def.accent);
        fill();
        closePath();

        fontSize(14.0f);
        fillColor(kColorTextPrimary);
        textAlign(ALIGN_CENTER | ALIGN_MIDDLE);
        text(gx + ghostW * 0.5f + 4.0f, gy + ghostH * 0.5f, def.name, nullptr);
    }

    void drawRack(float width, float height)
    {
        const float moduleW = rackModuleWidth(width);

        const std::vector<int> order = getActiveOrder();
        const float moduleH = kPedalCardH;
        const float stride = moduleH + kModuleGap;
        const float baseY = kPedalRackTop + scrollOffset;

        // Animated top-Y of every live slot. A card always owns its layout
        // slot - including the held card, whose slot stays open as the
        // landing well instead of the rest of the rack closing up around it
        // the instant it is picked up. moduleAnimOffset is added on top so
        // cards displaced by a reorder glide from their previous position
        // (see shiftModuleOffsetsAfterReflow()) and a just-dropped card
        // glides from the cursor into its slot.
        std::vector<float> slotY(order.size());
        int draggingSlot = -1;
        int settlingSlot = -1;
        for (size_t slot = 0; slot < order.size(); ++slot)
        {
            const int pedalIndex = order[slot];
            slotY[slot] = baseY + static_cast<float>(slot) * stride + moduleAnimOffset[pedalIndex];
            if (pedalIndex == draggingModuleIndex)
                draggingSlot = static_cast<int>(slot);
            if (pedalIndex == settlingModuleIndex)
                settlingSlot = static_cast<int>(slot);
        }

        save();
        // Clipped to the rack's own top, so a scrolled-up pedal card can't
        // visually draw above where the rack starts.
        scissor(kModuleLeft - 10.0f, kPedalRackTop, moduleW + 20.0f, height - kPedalRackTop);

        // Landing well: the open slot the held card will drop into, marked
        // with a quiet dark inset and a faint rim in the card's accent color
        // so the reorder target is obvious while dragging. It sits at the
        // pure layout slot (not the floating Y) and moves as the card is
        // dragged past its neighbours.
        if (draggingSlot >= 0)
        {
            const float wellY = baseY + static_cast<float>(draggingSlot) * stride;
            const Color accent = kPedalDefs[draggingModuleIndex].accent;
            beginPath();
            roundedRect(kModuleLeft + 2.0f, wellY + 2.0f, moduleW - 4.0f, moduleH - 4.0f, 9.0f);
            fillColor(Color(0, 0, 0, 0.22f));
            fill();
            closePath();
            beginPath();
            roundedRect(kModuleLeft + 2.0f, wellY + 2.0f, moduleW - 4.0f, moduleH - 4.0f, 9.0f);
            strokeWidth(1.4f);
            strokeColor(accent.withAlpha(0.40f));
            stroke();
            closePath();
        }

        // Signal-flow patch cable, one segment per gap between adjacent
        // cards. Every link is the same sober black rubber cable (the user
        // asked for one uniform black cable rather than a different accent
        // color per gap - the colored per-pedal hooks looked like stray
        // squiggles instead of a chain). The cable doesn't change color when
        // a pedal is bypassed: audio still passes through unprocessed in
        // this codebase, so the link stays visually intact and the card's
        // own switch/LED carries the bypass state. See drawCableConnector().
        // Cables follow the animated slotY so they stretch/move with a card
        // that is gliding. While a card is held, its slot is a hole: the
        // cable chain breaks there (a connector would just be noise chasing
        // the cursor, and bridging across the hole would draw a link that
        // doesn't exist once the card lands there). `flip` alternates by
        // slot parity rather than cable count so a card moving past others
        // doesn't flip the remaining cables.
        float prevBottomY = kRackTop;
        bool hasPrevCard = false;
        for (size_t slot = 0; slot < order.size(); ++slot)
        {
            const int pedalIndex = order[slot];
            if (pedalIndex == draggingModuleIndex)
            {
                hasPrevCard = false;
                continue;
            }

            // Patch cable from the previous card's bottom edge to this
            // card's top edge. The first visible card is the head of the
            // chain, so nothing is drawn above it - a connector hanging off
            // the rack's top edge only looked like a stray arrow pinned to
            // the header when the rack was scrolled.
            if (hasPrevCard)
                drawCableConnector(kModuleLeft + moduleW * 0.5f, prevBottomY, slotY[slot],
                                   moduleAlpha[pedalIndex], (slot % 2) == 0);

            prevBottomY = slotY[slot] + moduleH;
            hasPrevCard = true;
        }

        // Settled cards first. A settling card (just released, gliding into
        // its slot) is deferred to the end of the clipped pass so it stays
        // on top of its neighbours while it travels; the held card is drawn
        // after restore(), unclipped, at its floating Y.
        for (size_t slot = 0; slot < order.size(); ++slot)
        {
            const int pedalIndex = order[slot];
            if (pedalIndex == draggingModuleIndex || pedalIndex == settlingModuleIndex)
                continue;
            drawModuleCard(pedalIndex, slotY[slot], moduleW);
        }
        if (settlingSlot >= 0)
            drawModuleCard(settlingModuleIndex, slotY[settlingSlot], moduleW);

        restore();

        if (draggingSlot >= 0)
            drawModuleCard(draggingModuleIndex, dragModuleCurrentY, moduleW);

        // The rack's own scrollbar - geometry shared with the drag
        // hit-test in onMouse(), see rackScrollbarGeom().
        const ScrollbarGeom rackBar = rackScrollbarGeom();
        if (rackBar.visible)
        {
            beginPath();
            roundedRect(rackBar.x, rackBar.trackY, kScrollbarW, rackBar.trackH, 2.0f);
            fillColor(Color(255, 255, 255, 0.04f));
            fill();
            closePath();

            beginPath();
            roundedRect(rackBar.x, rackBar.thumbY, kScrollbarW, rackBar.thumbH, 2.0f);
            fillColor(kColorScrollbar);
            fill();
            closePath();
        }
    }

    // A fixed status panel filling what used to be dead space to the right
    // of the pedal rack (cards on their own only ever use the left ~400px
    // of the full-width card for knobs - see rackModuleWidth()'s comment).
    // Sits below the fixed Input panel in the same sidebar column (see
    // kStatusPanelTop). Shows things that don't belong on any one pedal
    // card: the host's sample rate and last-seen buffer size, and the NAM
    // block's loaded model - filename and architecture (confirms an A2
    // capture actually loaded as A2, not just silently falling back). No
    // Input Level meter here anymore - that used to be a second copy of
    // the one on the Input panel, kept around for when that panel had
    // scrolled out of view; now that the Input panel is fixed in this
    // same column instead of at the top of the scrollable rack, it's
    // always visible on its own and the duplicate was just clutter.
    void drawStatusSidebar(float width)
    {
        const float x = width - kSidebarWidth - 20.0f;
        const float y = kStatusPanelTop;
        const float h = kSidebarHeight;

        // The "Details" link is only live while it is actually drawn; see
        // onMouse()'s sidebar hit test.
        namDetailsVisible = false;

        beginPath();
        rect(x - 30.0f, y - 15.0f, kSidebarWidth + 60.0f, h + 60.0f);
        fillPaint(boxGradient(x, y + 5.0f, kSidebarWidth, h, 10.0f, 14.0f,
                               Color(0, 0, 0, 0.5f), Color(0, 0, 0, 0.0f)));
        fill();
        closePath();

        beginPath();
        roundedRect(x, y, kSidebarWidth, h, 10.0f);
        fillPaint(linearGradient(x, y, x, y + h,
                                  Color(kColorPanel, Color(255, 255, 255), 0.05f),
                                  Color(kColorPanel, Color(0, 0, 0), 0.2f)));
        fill();
        closePath();
        beginPath();
        roundedRect(x, y, kSidebarWidth, h, 10.0f);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, 0.07f));
        stroke();
        closePath();

        // Same dark-tinted header language as the pedal cards: steel-tinted
        // plate, light title, hairline bottom edge. The old light band made
        // the sidebar look like a leftover from a different UI.
        const Paint headerGrad = linearGradient(x, y, x, y + kModuleHeaderH,
                                                  Color(kColorInputAccent, Color(36, 36, 44), 0.80f),
                                                  Color(kColorInputAccent, Color(24, 24, 30), 0.88f));
        beginPath();
        roundedRect(x, y, kSidebarWidth, kModuleHeaderH, 10.0f);
        fillPaint(headerGrad);
        fill();
        closePath();
        beginPath();
        rect(x, y + kModuleHeaderH * 0.5f, kSidebarWidth, kModuleHeaderH * 0.5f);
        fillPaint(headerGrad);
        fill();
        closePath();
        beginPath();
        moveTo(x, y + kModuleHeaderH);
        lineTo(x + kSidebarWidth, y + kModuleHeaderH);
        strokeWidth(1.0f);
        strokeColor(kColorInputAccent.withAlpha(0.30f));
        stroke();
        closePath();

        // Small status pulse dot as this header's badge, echoing the badge
        // slot on the Input panel above.
        beginPath();
        circle(x + 22.0f, y + kModuleHeaderH * 0.5f, 4.5f);
        fillColor(kColorOn.withAlpha(0.20f));
        fill();
        closePath();
        beginPath();
        circle(x + 22.0f, y + kModuleHeaderH * 0.5f, 2.3f);
        fillColor(kColorOn);
        fill();
        closePath();

        fontSize(15.5f);
        fillColor(kColorTextPrimary);
        textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
        textLetterSpacing(0.3f);
        text(x + 36.0f, y + kModuleHeaderH * 0.5f, "Status", nullptr);
        textLetterSpacing(0.0f);

        const float labelX = x + 16.0f;
        const float valueX = x + kSidebarWidth - 16.0f;
        float rowY = y + kModuleHeaderH + 26.0f;

        char buf[32];

        std::snprintf(buf, sizeof(buf), "%.0f Hz", audioSampleRate());
        drawSidebarRow(labelX, valueX, rowY, "Sample Rate", buf);
        rowY += 24.0f;

        const int frames = static_cast<int>(displayValues[kParamBufferSize] + 0.5f);
        if (frames > 0)
            std::snprintf(buf, sizeof(buf), "%d smp", frames);
        else
            std::snprintf(buf, sizeof(buf), "-");
        drawSidebarRow(labelX, valueX, rowY, "Buffer Size", buf);
        rowY += 24.0f + 16.0f;

        beginPath();
        moveTo(labelX, rowY);
        lineTo(valueX, rowY);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, 0.08f));
        stroke();
        closePath();
        rowY += 22.0f;

        fontSize(11.0f);
        fillColor(kColorTextMuted);
        textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
        textLetterSpacing(0.4f);
        text(labelX, rowY, "NAM MODEL", nullptr);
        textLetterSpacing(0.0f);
        rowY += 22.0f;

        // Read straight from stateValues[kNamModelStateKey], same as the
        // pedal card's own file-loader button (drawFileLoaderButton()) -
        // that key is kept in sync directly by stateChanged() on every
        // pick, so it's what actually reflects reality across every plugin
        // format (unlike the old architecture-name push from ChainPlugin,
        // which was a no-op on VST3/CLAP - see kNamModelStateKey's comment
        // in ChainParameters.hpp). namArchitecture is derived client-side
        // from that same file by readNamArchitecture() in stateChanged(),
        // and doubles as the "did this actually look like a valid .nam
        // file" signal - empty means either nothing has been picked yet or
        // the last pick failed, either way there's nothing to show here.
        const auto namPathIt = stateValues.find(kNamModelStateKey);
        const std::string namLoadedPath = (namPathIt != stateValues.end()) ? namPathIt->second : std::string();

        if (namLoadedPath.empty() || namArchitecture.empty())
        {
            fontSize(12.5f);
            fillColor(kColorTextMuted);
            textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
            text(labelX, rowY, "No model loaded", nullptr);
        }
        else
        {
            const bool active = paramValues[kParamNamOn] > 0.5f && paramValues[kParamNamBypass] < 0.5f;

            beginPath();
            circle(labelX + 3.5f, rowY, 4.0f);
            fillColor(active ? kColorOn : kColorTextMuted);
            fill();
            closePath();

            const std::string filename = std::filesystem::path(namLoadedPath).filename().string();
            fontSize(12.5f);
            fillColor(kColorTextPrimary);
            textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
            // See truncateToFit()'s comment - same overflow problem as the
            // pedal card's file-loader button, just against the sidebar's
            // right edge (valueX) instead of a button's own width.
            const std::string fittedFilename = truncateToFit(filename, valueX - (labelX + 13.0f));
            text(labelX + 13.0f, rowY, fittedFilename.c_str(), nullptr);
            rowY += 19.0f;

            // "Details" is the sidebar's one-click path into the library
            // view, which doubles as a NAM/IR inspector: architecture,
            // sample rate, modeled_by, gear and tone_type, read out of the
            // file's own header. Measure it first so the architecture line
            // above gets whatever width is left, rather than running under
            // the link.
            const char* detailsLabel = "Details";
            fontSize(10.5f);
            DGL_NAMESPACE::Rectangle<float> detailsBounds;
            const float detailsW =
                textBounds(0.0f, 0.0f, detailsLabel, nullptr, detailsBounds);
            const float detailsGap = 12.0f;

            fontSize(11.0f);
            fillColor(kColorTextMuted);
            const float archWidth = std::max(30.0f, valueX - (labelX + 13.0f) - detailsW - detailsGap);
            const std::string fittedArch = truncateToFit(namArchitecture, archWidth);
            text(labelX + 13.0f, rowY, fittedArch.c_str(), nullptr);

            fontSize(10.5f);
            fillColor(kColorButtonAccent);
            textAlign(ALIGN_RIGHT | ALIGN_MIDDLE);
            text(valueX, rowY, detailsLabel, nullptr);

            // Click target a little larger than the glyphs so it is not a
            // pixel hunt; the link's own width plus padding either side.
            namDetailsX = valueX - detailsW - 4.0f;
            namDetailsY = rowY - 9.0f;
            namDetailsW = detailsW + 8.0f;
            namDetailsH = 18.0f;
            namDetailsVisible = true;
        }
    }

    // The sample rate the DSP is actually running at, as published through
    // kParamSampleRate (see its comment in ChainParameters.hpp). Falls back
    // to the UI's own getSampleRate() during the window between the UI being
    // constructed and the first parameter push reaching it, and to 44100 if
    // even that is unset - a 0 reaching Biquad::setParams() would divide by
    // zero.
    float audioSampleRate() const
    {
        const float published = displayValues[kParamSampleRate];
        if (published > 0.0f)
            return published;

        const float hostRate = getSampleRate();
        return hostRate > 0.0f ? hostRate : 44100.0f;
    }

    // One "label ......... value" row for drawStatusSidebar() above.
    void drawSidebarRow(float labelX, float valueX, float rowY, const char* label, const char* value)
    {
        fontSize(12.5f);
        fillColor(kColorTextMuted);
        textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
        text(labelX, rowY, label, nullptr);
        fillColor(kColorTextPrimary);
        textAlign(ALIGN_RIGHT | ALIGN_MIDDLE);
        text(valueX, rowY, value, nullptr);
    }

    // The fixed Input panel - a Gain trim knob plus a peak meter, pinned at
    // the top of the right-hand sidebar column (see kSidebarWidth's
    // comment), stacked above the Status panel below it. Moved out of the
    // pedal rack column entirely so it reads unambiguously as a fixed
    // utility stage rather than one of the reorderable pedals (see
    // kInputPedalIndex's comment) - it used to sit directly above the
    // rack, same width as a pedal card, which made it easy to mistake for
    // one at a glance even though it was never actually draggable.
    // Visually it still borrows the same card chrome as drawModuleCard,
    // just narrower, and skips everything that assumes a toggleable/
    // reorderable pedal: no on/off switch, no bypass chip, no remove
    // button, no drag handle.
    void drawInputPanel(float width)
    {
        const float x = width - kSidebarWidth - 20.0f;
        const float y = kRackTop;
        const float moduleW = kSidebarWidth;
        const float moduleH = kInputPanelH;

        beginPath();
        rect(x - 30.0f, y - 15.0f, moduleW + 60.0f, moduleH + 60.0f);
        fillPaint(boxGradient(x, y + 5.0f, moduleW, moduleH, 10.0f, 14.0f,
                               Color(0, 0, 0, 0.5f), Color(0, 0, 0, 0.0f)));
        fill();
        closePath();

        beginPath();
        roundedRect(x, y, moduleW, moduleH, 10.0f);
        fillPaint(linearGradient(x, y, x, y + moduleH,
                                  Color(kColorPanel, Color(255, 255, 255), 0.05f),
                                  Color(kColorPanel, Color(0, 0, 0), 0.2f)));
        fill();
        closePath();
        beginPath();
        roundedRect(x, y, moduleW, moduleH, 10.0f);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, 0.07f));
        stroke();
        closePath();

        // Dark-tinted header matching the pedal cards and the Status panel
        // below: steel-tinted plate, light title, hairline bottom edge.
        const Paint headerGrad = linearGradient(x, y, x, y + kModuleHeaderH,
                                                  Color(kColorInputAccent, Color(36, 36, 44), 0.78f),
                                                  Color(kColorInputAccent, Color(24, 24, 30), 0.86f));
        beginPath();
        roundedRect(x, y, moduleW, kModuleHeaderH, 10.0f);
        fillPaint(headerGrad);
        fill();
        closePath();
        beginPath();
        rect(x, y + kModuleHeaderH * 0.5f, moduleW, kModuleHeaderH * 0.5f);
        fillPaint(headerGrad);
        fill();
        closePath();
        beginPath();
        moveTo(x, y + kModuleHeaderH);
        lineTo(x + moduleW, y + kModuleHeaderH);
        strokeWidth(1.0f);
        strokeColor(kColorInputAccent.withAlpha(0.30f));
        stroke();
        closePath();

        // Small waveform badge: three rounded bars, echoing the level meter
        // next to the gain knob and giving Input the same badge slot the
        // pedal cards have.
        const float inBadgeSize = 22.0f;
        const float inBadgeX = x + 11.0f;
        const float inBadgeY = y + (kModuleHeaderH - inBadgeSize) * 0.5f;
        beginPath();
        roundedRect(inBadgeX, inBadgeY, inBadgeSize, inBadgeSize, 6.0f);
        fillPaint(linearGradient(inBadgeX, inBadgeY, inBadgeX, inBadgeY + inBadgeSize,
                                  kColorInputAccent.withAlpha(0.26f), kColorInputAccent.withAlpha(0.12f)));
        fill();
        closePath();
        beginPath();
        roundedRect(inBadgeX, inBadgeY, inBadgeSize, inBadgeSize, 6.0f);
        strokeWidth(1.0f);
        strokeColor(kColorInputAccent.withAlpha(0.45f));
        stroke();
        closePath();
        {
            const Color barColor = Color(kColorInputAccent, Color(255, 255, 255), 0.35f);
            const float barCx = inBadgeX + inBadgeSize * 0.5f;
            const float barCy = inBadgeY + inBadgeSize * 0.5f;
            struct WaveBar { float dx; float halfH; };
            const WaveBar bars[3] = { { -4.5f, 3.5f }, { 0.0f, 6.0f }, { 4.5f, 4.5f } };
            for (const WaveBar& bar : bars)
            {
                beginPath();
                roundedRect(barCx + bar.dx - 1.2f, barCy - bar.halfH, 2.4f, bar.halfH * 2.0f, 1.2f);
                fillColor(barColor);
                fill();
                closePath();
            }
        }

        fontSize(15.5f);
        fillColor(kColorTextPrimary);
        textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
        textLetterSpacing(0.3f);
        text(inBadgeX + inBadgeSize + 10.0f, y + kModuleHeaderH * 0.5f, "Input", nullptr);
        textLetterSpacing(0.0f);

        fontSize(10.0f);
        fillColor(kColorInputAccent.withAlpha(0.85f));
        textAlign(ALIGN_RIGHT | ALIGN_MIDDLE);
        textLetterSpacing(0.5f);
        text(x + moduleW - 12.0f, y + kModuleHeaderH * 0.5f, "ALWAYS ON", nullptr);
        textLetterSpacing(0.0f);

        const float knobCenterY = y + kModuleHeaderH + kKnobCenterYOffset;
        const float knobX = x + 50.0f;
        const bool isDraggingKnob = (draggingKnobPedal == kInputPedalIndex);
        const bool isEditingKnob = (editingKnobPedal == kInputPedalIndex);
        drawKnob(knobX, knobCenterY, kInputGainKnob, displayValues[kParamInputGain], kColorInputAccent, 1.0f,
                 isDraggingKnob, isEditingKnob);

        drawInputMeter(knobX + kKnobSpacing, knobCenterY, displayValues[kParamInputLevel]);
    }

    // A small peak meter next to the Input panel's Gain knob - green up
    // through yellow into red near 0dBFS, with a dark mask over the unlit
    // portion (same idea as DPF's own Meters example) so it reads as an
    // LED bargraph rather than a plain filled bar. Helps players set Gain
    // so they're not clipping into the Noise Gate/rest of the chain.
    void drawInputMeter(float cx, float centerY, float level)
    {
        const float meterH = kKnobRadius * 2.0f;
        const float x = cx - kMeterW * 0.5f;
        const float y = centerY - meterH * 0.5f;
        const float lit = std::max(0.0f, std::min(1.0f, level));

        fontSize(10.5f);
        fillColor(kColorTextMuted);
        textAlign(ALIGN_CENTER | ALIGN_BOTTOM);
        textLetterSpacing(0.4f);
        text(cx, y - 6.0f, "Level", nullptr);
        textLetterSpacing(0.0f);

        beginPath();
        roundedRect(x, y, kMeterW, meterH, 3.0f);
        fillColor(Color(0, 0, 0, 0.4f));
        fill();
        closePath();

        beginPath();
        roundedRect(x + 1.5f, y + 1.5f, kMeterW - 3.0f, meterH - 3.0f, 2.0f);
        fillPaint(linearGradient(x, y + meterH, x, y,
                                  kColorOn, Color(230, 70, 70)));
        fill();
        closePath();

        // Mask the unlit portion, top-down, in the panel's own background
        // shade so it blends with the card instead of reading as pure black.
        const float unlitH = (meterH - 3.0f) * (1.0f - lit);
        if (unlitH > 0.5f)
        {
            beginPath();
            rect(x + 1.5f, y + 1.5f, kMeterW - 3.0f, unlitH);
            fillColor(Color(kColorPanel, Color(0, 0, 0), 0.35f));
            fill();
            closePath();
        }

        beginPath();
        roundedRect(x, y, kMeterW, meterH, 3.0f);
        strokeWidth(1.0f);
        strokeColor(Color(0, 0, 0, 0.4f));
        stroke();
        closePath();

        // Same LCD-readout language as a knob's value chip below it.
        char buf[16];
        if (level > 0.0003f)
            std::snprintf(buf, sizeof(buf), "%.1fdB", 20.0f * std::log10(level));
        else
            std::snprintf(buf, sizeof(buf), "-inf");

        const bool hot = level >= 0.98f;
        const float chipY = y + meterH + kValueChipGap;
        beginPath();
        roundedRect(x - (kValueChipW - kMeterW) * 0.5f, chipY, kValueChipW, kValueChipH, 4.0f);
        fillColor(kColorTooltipBg);
        fill();
        closePath();
        beginPath();
        roundedRect(x - (kValueChipW - kMeterW) * 0.5f, chipY, kValueChipW, kValueChipH, 4.0f);
        strokeWidth(1.0f);
        strokeColor((hot ? Color(230, 90, 90) : Color(70, 70, 82)).withAlpha(hot ? 0.9f : 0.5f));
        stroke();
        closePath();

        fontSize(11.5f);
        fillColor(hot ? Color(230, 120, 120) : kColorInputAccent);
        textAlign(ALIGN_CENTER | ALIGN_MIDDLE);
        text(cx, chipY + kValueChipH * 0.5f, buf, nullptr);
    }

    // Emits a closed rect-ish path from (x,y) sized w x h, shaped per
    // StompShape - either NanoVG's own roundedRect (Standard/Mini/Wide,
    // varying only the corner radius) or a hand-built chamfered-corner path
    // (Angled/HexCut) for a sharper "milled enclosure" silhouette real
    // roundedRect can't produce. Caller does beginPath()/fill()-or-stroke()/
    // closePath() around this, same convention as every other shape drawn
    // in this file - this only emits the path commands. Reused for the
    // card's body, its border, its drag-highlight outline, and (scissored
    // to just the top kModuleHeaderH) its header plate, so all four always
    // trace the exact same silhouette without duplicating corner logic.
    void stompboxOutline(float x, float y, float w, float h, StompShape shape)
    {
        switch (shape)
        {
        case StompShape::Mini:
            roundedRect(x, y, w, h, 6.0f);
            break;
        case StompShape::Wide:
            roundedRect(x, y, w, h, 4.0f);
            break;
        case StompShape::Angled:
        {
            // Both top corners cut at 45 degrees - a rocker/treadle
            // silhouette, echoing a wah pedal's own wedge shape.
            const float c = 18.0f;
            moveTo(x + c, y);
            lineTo(x + w - c, y);
            lineTo(x + w, y + c);
            lineTo(x + w, y + h);
            lineTo(x, y + h);
            lineTo(x, y + c);
            break;
        }
        case StompShape::HexCut:
        {
            // All four corners cut at 45 degrees - an octagonal body,
            // reads as a fancier/boutique enclosure at a glance.
            const float c = 13.0f;
            moveTo(x + c, y);
            lineTo(x + w - c, y);
            lineTo(x + w, y + c);
            lineTo(x + w, y + h - c);
            lineTo(x + w - c, y + h);
            lineTo(x + c, y + h);
            lineTo(x, y + h - c);
            lineTo(x, y + c);
            break;
        }
        case StompShape::Standard:
        default:
            roundedRect(x, y, w, h, 10.0f);
            break;
        }
    }

    // The compact rocker+LED bypass toggle in a pedal card's header (see
    // drawModuleCard()) - lit/thumb-right when the pedal is active (on the
    // board and not bypassed), dark/thumb-left when bypassed. Replaces the
    // old full-width footswitch strip at the card's bottom: same on/off
    // meaning, just out of the reorderable chain body and far smaller, so
    // it doesn't dominate the card. Click hit-testing in onMouse() uses a
    // rect matching (cx, cy, kHeaderToggleW, kHeaderToggleH) here.
    //
    // Deliberately ignores the pedal's own accent color entirely (unlike
    // the first version of this, which tinted the track with it) - the
    // header plate behind it is already painted in that same accent, so a
    // same-hue toggle washed out against its own backdrop (worst case:
    // Delay's accent (95,225,145) is nearly identical to kColorOn). Same
    // fix the remove button already uses one line up: a track that's
    // always a fixed dark recess regardless of state or pedal, so it reads
    // as a distinct control against *any* header color, with kColorOn/
    // kColorOff (the app's one shared "is this thing active" language -
    // same green already used for the tuner and the NAM sidebar dot) doing
    // all the on/off signaling through the small LED alone.
    void drawHeaderToggle(float cx, float cy, bool isOn, float alpha)
    {
        const float w = kHeaderToggleW;
        const float h = kHeaderToggleH;
        const float x = cx - w * 0.5f;
        const float y = cy - h * 0.5f;
        const float r = h * 0.5f;
        const Color& ledColor = isOn ? kColorOn : kColorOff;

        // Soft halo while lit - same "this is active" cue as the old
        // footswitch's glow, just scaled down to fit the header.
        if (isOn)
        {
            beginPath();
            circle(cx, cy, h * 1.6f);
            fillPaint(radialGradient(cx, cy, r * 0.6f, h * 1.6f,
                                      kColorOn.withAlpha(0.4f * alpha), kColorOn.withAlpha(0.0f)));
            fill();
            closePath();
        }

        // Track (pill background) - always a fixed dark recess, same
        // reasoning as the remove button's chip just above it: a constant
        // backdrop is what keeps this legible against every pedal's own
        // header color, not just some of them.
        beginPath();
        roundedRect(x, y, w, h, r);
        fillPaint(linearGradient(x, y, x, y + h, Color(0, 0, 0, 0.45f * alpha), Color(0, 0, 0, 0.66f * alpha)));
        fill();
        closePath();
        beginPath();
        roundedRect(x, y, w, h, r);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, (isOn ? 0.24f : 0.14f) * alpha));
        stroke();
        closePath();

        // Thumb - slides to the lit side, brushed metal, with a small
        // bright LED dot inset that carries the actual on/off color.
        const float thumbR = r - 1.5f;
        const float thumbCx = isOn ? (x + w - r) : (x + r);
        beginPath();
        circle(thumbCx, cy + 0.5f, thumbR);
        fillColor(Color(0, 0, 0, 0.3f * alpha));
        fill();
        closePath();
        beginPath();
        circle(thumbCx, cy, thumbR);
        fillPaint(radialGradient(thumbCx - thumbR * 0.3f, cy - thumbR * 0.3f, 0.5f, thumbR * 1.4f,
                                  Color(255, 255, 255, alpha), Color(210, 210, 216, alpha)));
        fill();
        closePath();
        beginPath();
        circle(thumbCx, cy, thumbR * 0.42f);
        fillColor(ledColor.withAlpha(alpha));
        fill();
        closePath();
    }

    // A short patch cable joining two adjacent pedal cards across the
    // kModuleGap. Every link is one uniform black rubber instrument cable
    // with black 1/4" plug barrels at both ends - no per-card accent color
    // and no active/bypassed recoloring. The earlier accent-colored hooks
    // read as random stray marks rather than one coherent chain, and the
    // user explicitly asked for the chain to be a single black color. When a
    // card is dimmed (being dragged, fading in) `alpha` fades the whole
    // cable with it. The cable leaves the upper card's bottom edge, S-bends
    // across the gap and plugs into the lower card's top edge; alternating
    // which side it leaves from (`flip`, by link parity) makes consecutive
    // links read like a hand-patched board. Anything shorter than 10px (the
    // dragged-card hole, a clipped first row) skips the cable instead of
    // squashing it.
    void drawCableConnector(float cx, float topY, float bottomY, float alpha, bool flip)
    {
        const float span = bottomY - topY;
        if (span < 10.0f)
            return;

        const float dir = flip ? -1.0f : 1.0f;
        const float startX = cx - 8.0f * dir;
        const float endX = cx + 8.0f * dir;
        const float y0 = topY + 2.6f;
        const float y1 = bottomY - 2.6f;
        const float bend = (y1 - y0) * 0.48f;

        const auto traceCable = [&]() {
            moveTo(startX, y0);
            bezierTo(startX, y0 + bend, endX, y1 - bend, endX, y1);
        };

        lineCap(ROUND);
        // Soft graphite edge under the cord: the gap behind the cards is
        // already near-black, so a pure black stroke would vanish without
        // this slightly lighter rim outlining the cable's S-curve.
        beginPath();
        traceCable();
        strokeWidth(4.6f);
        strokeColor(Color(118, 124, 140, alpha * 0.42f));
        stroke();
        closePath();
        // Black rubber jacket.
        beginPath();
        traceCable();
        strokeWidth(3.3f);
        strokeColor(Color(9, 10, 13, alpha));
        stroke();
        closePath();
        // Thin cool highlight down the middle: a glossy rubber sheen so it
        // reads as a physical black cable rather than a flat dark line.
        beginPath();
        traceCable();
        strokeWidth(0.8f);
        strokeColor(Color(168, 176, 194, alpha * 0.36f));
        stroke();
        closePath();
        lineCap(BUTT);

        // Plug barrels straddle each card's edge like 1/4" connectors: a
        // black metal cylinder with a top highlight and a thin cool rim,
        // covering the raw stroke endpoints so the cable plugs in cleanly.
        const auto drawPlug = [&](float px, float py) {
            beginPath();
            roundedRect(px - 4.3f, py - 2.4f, 8.6f, 4.8f, 1.8f);
            fillPaint(linearGradient(px, py - 2.4f, px, py + 2.4f,
                                      Color(64, 67, 78, alpha), Color(10, 11, 14, alpha)));
            fill();
            closePath();
            beginPath();
            roundedRect(px - 4.3f, py - 2.4f, 8.6f, 4.8f, 1.8f);
            strokeWidth(0.9f);
            strokeColor(Color(132, 138, 154, alpha * 0.55f));
            stroke();
            closePath();
        };
        drawPlug(startX, topY + 1.6f);
        drawPlug(endX, bottomY - 1.6f);
    }

    // The small badge glyph drawn in each card's header (see
    // drawModuleCard()), unique per effect type - deliberately simple
    // shapes (a handful of primitives each) rather than full illustrations,
    // since a header badge only ever renders at ~18px.
    void drawStompIcon(float cx, float cy, StompIcon icon, const Color& color, float alpha)
    {
        strokeColor(color.withAlpha(alpha));
        fillColor(color.withAlpha(alpha));
        strokeWidth(1.4f);

        switch (icon)
        {
        case StompIcon::Gate:
        {
            // Three upright bars, like a gate/fence - closed off.
            for (float dx : { -5.0f, 0.0f, 5.0f })
            {
                beginPath();
                moveTo(cx + dx, cy - 6.0f);
                lineTo(cx + dx, cy + 6.0f);
                stroke();
                closePath();
            }
            break;
        }
        case StompIcon::Compressor:
        {
            // Two uneven meter bars - squashing a tall signal down.
            beginPath();
            roundedRect(cx - 6.0f, cy - 6.0f, 4.0f, 12.0f, 1.0f);
            fill();
            closePath();
            beginPath();
            roundedRect(cx + 2.0f, cy - 2.0f, 4.0f, 8.0f, 1.0f);
            fill();
            closePath();
            break;
        }
        case StompIcon::Wah:
        {
            // A rocker/treadle wedge, viewed from the side.
            beginPath();
            moveTo(cx - 7.0f, cy + 6.0f);
            lineTo(cx + 7.0f, cy + 2.0f);
            lineTo(cx + 7.0f, cy + 6.0f);
            closePath();
            fill();
            beginPath();
            moveTo(cx - 7.0f, cy + 6.0f);
            lineTo(cx + 7.0f, cy + 2.0f);
            stroke();
            closePath();
            break;
        }
        case StompIcon::Overdrive:
        {
            // A softly clipped/flattened sine wave.
            beginPath();
            for (int i = 0; i <= 12; ++i)
            {
                const float t = static_cast<float>(i) / 12.0f;
                const float x = cx - 7.0f + t * 14.0f;
                float s = std::sin(t * 2.0f * static_cast<float>(M_PI));
                s = std::max(-0.6f, std::min(0.6f, s)); // clip - the "drive"
                const float yy = cy - s * 6.0f;
                if (i == 0) moveTo(x, yy); else lineTo(x, yy);
            }
            stroke();
            closePath();
            break;
        }
        case StompIcon::Distortion:
        {
            // A hard-clipped, squared-off wave - more aggressive than Overdrive's.
            beginPath();
            moveTo(cx - 7.0f, cy);
            lineTo(cx - 3.5f, cy);
            lineTo(cx - 3.5f, cy - 6.0f);
            lineTo(cx + 0.0f, cy - 6.0f);
            lineTo(cx + 0.0f, cy + 6.0f);
            lineTo(cx + 3.5f, cy + 6.0f);
            lineTo(cx + 3.5f, cy);
            lineTo(cx + 7.0f, cy);
            stroke();
            closePath();
            break;
        }
        case StompIcon::AmpHead:
        {
            // A small amp-stack silhouette: cabinet body, control panel
            // line, two knobs.
            beginPath();
            roundedRect(cx - 8.0f, cy - 5.0f, 16.0f, 10.0f, 1.5f);
            stroke();
            closePath();
            beginPath();
            moveTo(cx - 8.0f, cy);
            lineTo(cx + 8.0f, cy);
            stroke();
            closePath();
            beginPath();
            circle(cx - 3.0f, cy - 2.5f, 1.3f);
            circle(cx + 3.0f, cy - 2.5f, 1.3f);
            fill();
            closePath();
            break;
        }
        case StompIcon::Cabinet:
        {
            // A speaker cone - concentric circles.
            for (float r : { 7.0f, 4.0f, 1.5f })
            {
                beginPath();
                circle(cx, cy, r);
                stroke();
                closePath();
            }
            break;
        }
        case StompIcon::Chorus:
        {
            // Two overlapping sine waves, slightly out of phase - a doubled voice.
            for (float phase : { 0.0f, 0.9f })
            {
                beginPath();
                for (int i = 0; i <= 12; ++i)
                {
                    const float t = static_cast<float>(i) / 12.0f;
                    const float x = cx - 7.0f + t * 14.0f;
                    const float yy = cy - std::sin(t * 2.0f * static_cast<float>(M_PI) + phase) * 4.5f;
                    if (i == 0) moveTo(x, yy); else lineTo(x, yy);
                }
                strokeColor(color.withAlpha(alpha * (phase == 0.0f ? 1.0f : 0.55f)));
                stroke();
                closePath();
            }
            break;
        }
        case StompIcon::Phaser:
        {
            // A swirl/spiral.
            beginPath();
            const int steps = 24;
            for (int i = 0; i <= steps; ++i)
            {
                const float t = static_cast<float>(i) / steps;
                const float ang = t * 3.0f * static_cast<float>(M_PI);
                const float r = 1.0f + t * 6.5f;
                const float x = cx + std::cos(ang) * r;
                const float yy = cy + std::sin(ang) * r;
                if (i == 0) moveTo(x, yy); else lineTo(x, yy);
            }
            stroke();
            closePath();
            break;
        }
        case StompIcon::Tremolo:
        {
            // A sine wave with amplitude tick marks - modulated level.
            beginPath();
            for (int i = 0; i <= 12; ++i)
            {
                const float t = static_cast<float>(i) / 12.0f;
                const float x = cx - 7.0f + t * 14.0f;
                const float yy = cy - std::sin(t * 3.0f * static_cast<float>(M_PI)) * 5.0f;
                if (i == 0) moveTo(x, yy); else lineTo(x, yy);
            }
            stroke();
            closePath();
            break;
        }
        case StompIcon::Delay:
        {
            // Repeating echo arcs, fading out.
            float a = alpha;
            for (float r : { 2.0f, 4.5f, 7.0f })
            {
                beginPath();
                strokeColor(color.withAlpha(a));
                // A partial arc via a short polyline quarter-circle.
                const int steps = 8;
                for (int i = 0; i <= steps; ++i)
                {
                    const float ang = -0.9f + (static_cast<float>(i) / steps) * 1.8f;
                    const float x = cx - 2.0f + std::cos(ang) * r;
                    const float yy = cy + std::sin(ang) * r;
                    if (i == 0) moveTo(x, yy); else lineTo(x, yy);
                }
                stroke();
                closePath();
                a *= 0.6f;
            }
            break;
        }
        case StompIcon::Reverb:
        {
            // A spring coil, viewed from the side - a zigzag.
            beginPath();
            const int coils = 5;
            for (int i = 0; i <= coils; ++i)
            {
                const float t = static_cast<float>(i) / coils;
                const float x = cx - 7.0f + t * 14.0f;
                const float yy = cy + ((i % 2 == 0) ? -4.5f : 4.5f);
                if (i == 0) moveTo(x, yy); else lineTo(x, yy);
            }
            stroke();
            closePath();
            break;
        }
        case StompIcon::Neural:
        {
            // A small node graph - captures "neural network" without
            // trying to draw an actual amp/cab.
            const float nodes[3][2] = { { -6.0f, 5.0f }, { -6.0f, -5.0f }, { 6.0f, 0.0f } };
            beginPath();
            moveTo(cx + nodes[0][0], cy + nodes[0][1]);
            lineTo(cx + nodes[2][0], cy + nodes[2][1]);
            moveTo(cx + nodes[1][0], cy + nodes[1][1]);
            lineTo(cx + nodes[2][0], cy + nodes[2][1]);
            stroke();
            closePath();
            for (const auto& n : nodes)
            {
                beginPath();
                circle(cx + n[0], cy + n[1], 2.2f);
                fill();
                closePath();
            }
            break;
        }
        case StompIcon::Autotune:
        {
            // A simple microphone: rounded capsule head, a stand, and a
            // small base - reads as "vocal" at a glance among the guitar
            // pedal icons around it.
            beginPath();
            roundedRect(cx - 3.5f, cy - 7.0f, 7.0f, 10.0f, 3.5f);
            fill();
            closePath();
            beginPath();
            arc(cx, cy - 1.0f, 6.0f, 0.15f * static_cast<float>(M_PI), 0.85f * static_cast<float>(M_PI), CW);
            stroke();
            closePath();
            beginPath();
            moveTo(cx, cy + 5.0f);
            lineTo(cx, cy + 8.0f);
            moveTo(cx - 3.5f, cy + 8.0f);
            lineTo(cx + 3.5f, cy + 8.0f);
            stroke();
            closePath();
            break;
        }
        case StompIcon::DeEsser:
        {
            // A sharp, jagged high-frequency spike (the "s" hiss) with a
            // downward arrow next to it - being pushed down, unlike
            // Overdrive/Distortion's icons which show a wave getting
            // clipped rather than reduced.
            beginPath();
            moveTo(cx - 8.0f, cy + 2.0f);
            lineTo(cx - 5.0f, cy - 6.0f);
            lineTo(cx - 2.0f, cy + 2.0f);
            lineTo(cx + 1.0f, cy - 6.0f);
            stroke();
            closePath();
            beginPath();
            moveTo(cx + 5.0f, cy - 5.0f);
            lineTo(cx + 5.0f, cy + 5.0f);
            moveTo(cx + 2.0f, cy + 2.0f);
            lineTo(cx + 5.0f, cy + 6.0f);
            lineTo(cx + 8.0f, cy + 2.0f);
            stroke();
            closePath();
            break;
        }
        case StompIcon::Eq:
        {
            // Three graphic-EQ slider tracks (the classic "volume fader"
            // look) with the knob dot sitting at a different height on
            // each - low/mid/high, reading as an EQ at a glance the same
            // way Compressor's two uneven meter bars do above.
            const float dx[3]  = { -6.0f, 0.0f, 6.0f };
            const float dot[3] = { 2.0f, -3.0f, 4.0f }; // low boosted, mid cut, high boosted
            for (int i = 0; i < 3; ++i)
            {
                beginPath();
                moveTo(cx + dx[i], cy - 7.0f);
                lineTo(cx + dx[i], cy + 7.0f);
                stroke();
                closePath();
                beginPath();
                circle(cx + dx[i], cy + dot[i], 1.8f);
                fill();
                closePath();
            }
            break;
        }
        case StompIcon::Doubler:
        {
            // Two overlapping circles (a Venn-diagram "two voices layered
            // into one" read) - distinct from Chorus's two offset sine
            // waves above, since a doubler isn't a modulation effect the
            // way chorus/phaser/tremolo are, it's literally a second copy.
            beginPath();
            circle(cx - 3.0f, cy, 6.0f);
            stroke();
            closePath();
            beginPath();
            circle(cx + 3.0f, cy, 6.0f);
            stroke();
            closePath();
            break;
        }
        case StompIcon::Harmonizer:
        {
            // Two stacked musical notes (a chord/harmony), simplified to
            // filled note-heads with stems - reads as "harmony" at a
            // glance among the other, more waveform-oriented icons.
            for (const float dx : { -4.0f, 3.0f })
            {
                const float noteY = (dx < 0.0f) ? cy + 3.0f : cy - 1.0f;
                beginPath();
                circle(cx + dx, noteY, 2.2f);
                fill();
                closePath();
                beginPath();
                moveTo(cx + dx + 2.0f, noteY - 0.5f);
                lineTo(cx + dx + 2.0f, noteY - 8.0f);
                stroke();
                closePath();
            }
            break;
        }
        case StompIcon::Exciter:
        {
            // A sparkle/star-burst - radiating lines from a center point,
            // the classic "shine/brightness" visual shorthand, for an
            // effect that's literally adding sparkle to the top end.
            for (int i = 0; i < 8; ++i)
            {
                const float ang = static_cast<float>(i) * static_cast<float>(M_PI) / 4.0f;
                const float r0 = 2.5f, r1 = (i % 2 == 0) ? 8.0f : 5.5f;
                beginPath();
                moveTo(cx + std::cos(ang) * r0, cy + std::sin(ang) * r0);
                lineTo(cx + std::cos(ang) * r1, cy + std::sin(ang) * r1);
                stroke();
                closePath();
            }
            break;
        }
        case StompIcon::None:
        default:
            break;
        }
    }

    // Amp Type visual identity - see kAmpVoicings (core/AmpBlock.hpp) for
    // the sonic side of each voicing. Modern keeps the card's original
    // look (Wide utility-box, cool blue, flat rack-head icon) so nothing
    // changes for anyone who's never touched the Type knob; Vintage/
    // Crunch/Hi-Gain each get their own accent color + card silhouette +
    // badge icon so switching Amp Type actually reads as swapping in a
    // *different pedal*, not just relabeling one knob - the same
    // "distinct enclosure" language StompShape already gives every other
    // pedal type in kPedalDefs, just driven by a live parameter instead
    // of a fixed table entry. Applied in drawModuleCard() below, wherever
    // it would otherwise read def.accent/def.shape/def.icon for the Amp
    // card specifically (identified by StompIcon::AmpHead).
    static Color ampAccentForType(int ampType)
    {
        switch (ampType)
        {
        case 1: return Color(205, 155, 90);  // Vintage - warm tweed/amber
        case 2: return Color(215, 65, 50);   // Crunch - British stack red
        case 3: return Color(150, 70, 225);  // Hi-Gain - aggressive violet
        case 0:
        default: return Color(90, 170, 255); // Modern - original cool blue
        }
    }

    static StompShape ampShapeForType(int ampType)
    {
        switch (ampType)
        {
        case 1: return StompShape::Standard; // Vintage - rounded combo corners
        case 2: return StompShape::Angled;   // Crunch - wedge-topped half-stack
        case 3: return StompShape::HexCut;   // Hi-Gain - chamfered boutique/spiky
        case 0:
        default: return StompShape::Wide;    // Modern - original utility-box head
        }
    }

    // The actual "different pedal" cue for Amp Type - a distinct surface
    // texture/trim covering the card's knob area (not just its accent
    // color or corner-cut silhouette, which read as a subtle skin rather
    // than a different enclosure). Drawn once, behind the knobs, clipped
    // to the knob-area rect (below the header, inset a little so it can't
    // bleed past HexCut/Angled's own corner chamfers). Modeled after real
    // amp/cab surface finishes: tweed cloth weave, a checkered British
    // grille with piping, a brushed/diagonal-cut boutique panel.
    void drawAmpCardTexture(float x, float y, float w, float h, int ampType, const Color& accent, float alpha)
    {
        save();
        intersectScissor(x, y, w, h);

        switch (ampType)
        {
        case 1: // Vintage - woven tweed-cloth crosshatch, warm and soft
        {
            strokeWidth(1.0f);
            strokeColor(Color(60, 40, 15, 0.12f * alpha));
            const float step = 9.0f;
            for (float d = -h; d < w + h; d += step)
            {
                beginPath();
                moveTo(x + d, y);
                lineTo(x + d - h, y + h);
                stroke();
                closePath();
                beginPath();
                moveTo(x + d, y);
                lineTo(x + d + h, y + h);
                stroke();
                closePath();
            }
            break;
        }
        case 2: // Crunch - perforated British grille cloth + gold piping trim
        {
            fillColor(Color(0, 0, 0, 0.16f * alpha));
            const float step = 10.0f;
            for (float yy = y + 6.0f; yy < y + h - 6.0f; yy += step)
            {
                for (float xx = x + 6.0f; xx < x + w - 6.0f; xx += step)
                {
                    beginPath();
                    circle(xx, yy, 1.1f);
                    fill();
                    closePath();
                }
            }
            strokeWidth(1.5f);
            strokeColor(Color(225, 195, 120, 0.4f * alpha));
            beginPath();
            roundedRect(x + 6.0f, y + 6.0f, w - 12.0f, h - 12.0f, 4.0f);
            stroke();
            closePath();
            break;
        }
        case 3: // Hi-Gain - tight diagonal brushed panel + a sharp accent slash
        {
            strokeWidth(0.75f);
            strokeColor(Color(0, 0, 0, 0.22f * alpha));
            const float step = 5.0f;
            for (float d = -h; d < w + h; d += step)
            {
                beginPath();
                moveTo(x + d, y);
                lineTo(x + d + h, y + h);
                stroke();
                closePath();
            }
            strokeWidth(2.0f);
            strokeColor(accent.withAlpha(0.55f * alpha));
            beginPath();
            moveTo(x + w - 46.0f, y);
            lineTo(x + w, y + 30.0f);
            stroke();
            closePath();
            break;
        }
        case 0:
        default: // Modern - faint rackmount vent slits, tucked in a corner
        {
            strokeWidth(1.2f);
            strokeColor(Color(255, 255, 255, 0.07f * alpha));
            for (int i = 0; i < 5; ++i)
            {
                const float yy = y + h - 16.0f + i * 3.0f;
                beginPath();
                moveTo(x + w - 50.0f, yy);
                lineTo(x + w - 10.0f, yy);
                stroke();
                closePath();
            }
            break;
        }
        }

        restore();
    }

    // Per-Amp-Type badge icon, drawn instead of StompIcon::AmpHead's usual
    // fixed glyph (see drawStompIcon() above) - same idea as
    // ampAccentForType()/ampShapeForType() just above, driven by the live
    // Amp Type parameter rather than a fixed StompIcon.
    void drawAmpHeadIcon(float cx, float cy, int ampType, const Color& color, float alpha)
    {
        strokeColor(color.withAlpha(alpha));
        fillColor(color.withAlpha(alpha));
        strokeWidth(1.4f);

        switch (ampType)
        {
        case 1: // Vintage - round-cornered combo, one big center knob, tweed-cloth lines
        {
            beginPath();
            roundedRect(cx - 8.0f, cy - 5.0f, 16.0f, 10.0f, 4.0f);
            stroke();
            closePath();
            beginPath();
            circle(cx, cy - 1.0f, 2.2f);
            stroke();
            closePath();
            for (float dy : { 2.5f, 4.0f })
            {
                beginPath();
                moveTo(cx - 6.0f, cy + dy);
                lineTo(cx + 6.0f, cy + dy);
                stroke();
                closePath();
            }
            break;
        }
        case 2: // Crunch - angled British half-stack wedge, piping + 2 knobs
        {
            beginPath();
            moveTo(cx - 8.0f, cy + 5.0f);
            lineTo(cx - 6.0f, cy - 5.0f);
            lineTo(cx + 6.0f, cy - 5.0f);
            lineTo(cx + 8.0f, cy + 5.0f);
            closePath();
            stroke();
            beginPath();
            moveTo(cx - 6.5f, cy - 1.5f);
            lineTo(cx + 6.5f, cy - 1.5f);
            stroke();
            closePath();
            beginPath();
            circle(cx - 3.0f, cy + 1.5f, 1.2f);
            circle(cx + 3.0f, cy + 1.5f, 1.2f);
            fill();
            closePath();
            break;
        }
        case 3: // Hi-Gain - spiked crown over a narrow body, aggressive
        {
            beginPath();
            roundedRect(cx - 8.0f, cy - 1.0f, 16.0f, 8.0f, 1.0f);
            stroke();
            closePath();
            beginPath();
            moveTo(cx - 8.0f, cy - 1.0f);
            lineTo(cx - 5.0f, cy - 7.0f);
            lineTo(cx - 2.0f, cy - 1.0f);
            lineTo(cx + 1.0f, cy - 7.0f);
            lineTo(cx + 4.0f, cy - 1.0f);
            lineTo(cx + 8.0f, cy - 7.0f);
            stroke();
            closePath();
            beginPath();
            circle(cx - 3.0f, cy + 3.0f, 1.1f);
            circle(cx + 3.0f, cy + 3.0f, 1.1f);
            fill();
            closePath();
            break;
        }
        case 0:
        default: // Modern - the card's original flat utility-box head
        {
            beginPath();
            roundedRect(cx - 8.0f, cy - 5.0f, 16.0f, 10.0f, 1.5f);
            stroke();
            closePath();
            beginPath();
            moveTo(cx - 8.0f, cy);
            lineTo(cx + 8.0f, cy);
            stroke();
            closePath();
            beginPath();
            circle(cx - 3.0f, cy - 2.5f, 1.3f);
            circle(cx + 3.0f, cy - 2.5f, 1.3f);
            fill();
            closePath();
            break;
        }
        }
    }

    // x position on the EQ curve graph for a given frequency (log-mapped
    // across kEqGraphMinHz..kEqGraphMaxHz) - shared by drawEqCurve() and
    // onMouse()/onMotion()'s hit-testing/dragging so they can't drift
    // apart, same reasoning as rackModuleWidth().
    static float eqFreqToX(float freq, float x, float w)
    {
        const float t = (std::log10(freq) - std::log10(kEqGraphMinHz)) /
                         (std::log10(kEqGraphMaxHz) - std::log10(kEqGraphMinHz));
        return x + std::clamp(t, 0.0f, 1.0f) * w;
    }

    // y position on the EQ curve graph for a given gain in dB (linear
    // across -kEqGainRangeDB..+kEqGainRangeDB) - same sharing reasoning
    // as eqFreqToX() above.
    static float eqGainToY(float gainDB, float y, float h)
    {
        const float t = (gainDB + kEqGainRangeDB) / (2.0f * kEqGainRangeDB);
        return y + h * (1.0f - std::clamp(t, 0.0f, 1.0f));
    }

    // The EQ pedal's curve graph - a log-frequency/dB response plot (like
    // a real parametric EQ plugin) with one draggable point per band,
    // replacing the generic knob row entirely for this one pedal (see
    // hasEqCurve). The curve is the actual combined magnitude response of
    // the three live Biquads (core/Biquad.hpp's magnitudeDB(), summed in
    // dB since the bands run in series), not a visual approximation - it
    // moves in lock-step with what the DSP is really doing.
    void drawEqCurve(float x, float y, float w, float h, float alpha)
    {
        ampforge::Biquad bands[3];
        for (int i = 0; i < 3; ++i)
        {
            // The DSP's real sample rate, not the UI's own getSampleRate() -
            // see kParamSampleRate's comment in ChainParameters.hpp.
            bands[i].setSampleRate(audioSampleRate());
            bands[i].setParams(kEqBands[i].type, paramValues[kEqBands[i].freqParam],
                                paramValues[kEqBands[i].gainParam], kEqBands[i].q);
        }

        beginPath();
        rect(x, y, w, h);
        fillColor(Color(0, 0, 0, 0.25f * alpha));
        fill();
        closePath();

        // A few sparse gridlines - full axis labels don't fit this card's
        // height, so just enough to read roughly where a band sits.
        for (const float f : { 100.0f, 1000.0f, 10000.0f })
        {
            const float gx = eqFreqToX(f, x, w);
            beginPath();
            moveTo(gx, y);
            lineTo(gx, y + h);
            strokeWidth(1.0f);
            strokeColor(Color(255, 255, 255, 0.06f * alpha));
            stroke();
            closePath();
        }
        const float zeroY = eqGainToY(0.0f, y, h);
        beginPath();
        moveTo(x, zeroY);
        lineTo(x + w, zeroY);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, 0.12f * alpha));
        stroke();
        closePath();

        static constexpr int kCurveSteps = 48;
        float curveX[kCurveSteps + 1];
        float curveY[kCurveSteps + 1];
        for (int i = 0; i <= kCurveSteps; ++i)
        {
            const float t = static_cast<float>(i) / kCurveSteps;
            const float freq = kEqGraphMinHz * std::pow(kEqGraphMaxHz / kEqGraphMinHz, t);
            float totalDB = 0.0f;
            for (const auto& band : bands)
                totalDB += band.magnitudeDB(freq);
            curveX[i] = x + t * w;
            curveY[i] = eqGainToY(totalDB, y, h);
        }

        // Filled from the curve down to 0dB (like a real EQ plugin) so
        // boosts/cuts read as "more/less area" at a glance, not just a
        // squiggly line - a separate path from the outline below (its
        // extra baseline-closing segments shouldn't be stroked).
        beginPath();
        moveTo(curveX[0], curveY[0]);
        for (int i = 1; i <= kCurveSteps; ++i)
            lineTo(curveX[i], curveY[i]);
        lineTo(x + w, zeroY);
        lineTo(x, zeroY);
        closePath();
        fillPaint(linearGradient(x, y, x, y + h,
                                  Color(170, 210, 90, 0.35f * alpha), Color(170, 210, 90, 0.05f * alpha)));
        fill();

        beginPath();
        moveTo(curveX[0], curveY[0]);
        for (int i = 1; i <= kCurveSteps; ++i)
            lineTo(curveX[i], curveY[i]);
        strokeWidth(2.0f);
        strokeColor(Color(190, 225, 130, alpha));
        stroke();
        closePath();

        beginPath();
        rect(x, y, w, h);
        strokeWidth(1.0f);
        strokeColor(Color(255, 255, 255, 0.1f * alpha));
        stroke();
        closePath();

        // One draggable point per band, grown slightly while it's the one
        // being dragged.
        for (int i = 0; i < 3; ++i)
        {
            const float px = eqFreqToX(paramValues[kEqBands[i].freqParam], x, w);
            const float py = eqGainToY(paramValues[kEqBands[i].gainParam], y, h);
            const float r = (eqDraggingBand == i) ? 7.0f : 5.5f;

            beginPath();
            circle(px, py, r + 1.5f);
            fillColor(Color(0, 0, 0, 0.4f * alpha));
            fill();
            closePath();
            beginPath();
            circle(px, py, r);
            fillColor(Color(230, 240, 210, alpha));
            fill();
            closePath();
            beginPath();
            circle(px, py, r);
            strokeWidth(1.0f);
            strokeColor(Color(90, 110, 40, alpha));
            stroke();
            closePath();
        }
    }

    // Draws one pedal card at the given top-Y. Used both for the normal
    // stacked rack and (with a live, cursor-following y) for whichever card
    // is currently being dragged to reorder.
    void drawModuleCard(int pedalIndex, float y, float moduleW)
    {
            const PedalDef& def = kPedalDefs[pedalIndex];
            // Amp's card visuals (accent/shape/icon) come from its live
            // Type parameter instead of def's fixed fields when this is
            // the Amp card - see ampAccentForType()'s comment above.
            const bool isAmpCard = (def.icon == StompIcon::AmpHead);
            const int ampTypeForCard = isAmpCard
                ? std::clamp(static_cast<int>(std::round(displayValues[kParamAmpType])), 0, ampforge::kAmpVoicingCount - 1)
                : 0;
            const Color baseAccent = isAmpCard ? ampAccentForType(ampTypeForCard) : def.accent;
            const StompShape effectiveShape = isAmpCard ? ampShapeForType(ampTypeForCard) : def.shape;
            const float moduleH = kPedalCardH;
            const bool isLifted = (pedalIndex == draggingModuleIndex || pedalIndex == settlingModuleIndex);
            const bool isBypassed = (def.bypassParam >= 0) && (paramValues[def.bypassParam] > 0.5f);
            const float alpha = moduleAlpha[pedalIndex];
            const float drawY = y + (1.0f - alpha) * 16.0f; // slide in/out

            // While bypassed, the card stays fully opaque and legible - only
            // its accent color desaturates to a neutral metal tone (like a
            // stomp box with its LED dark) and the knob area dims slightly,
            // rather than the whole card fading into a washed-out ghost of
            // itself. Much clearer at a glance than a flat opacity cut.
            const Color cardAccent = isBypassed ? baseAccent.asGrayscale() : baseAccent;
            const float knobAlpha = isBypassed ? alpha * 0.72f : alpha;

            // Drop shadow, for a bit of depth against the rack background -
            // bigger and darker while being dragged, so the card reads as
            // physically "picked up" off the rack rather than just outlined.
            // A plain soft-edged rect regardless of the card's own shape -
            // real shadows blur past any silhouette detail anyway.
            const float shadowOffset = isLifted ? 12.0f : 5.0f;
            const float shadowFeather = isLifted ? 26.0f : 14.0f;
            const float shadowAlpha = isLifted ? 0.75f : 0.5f;
            beginPath();
            rect(kModuleLeft - 30.0f, drawY - 15.0f, moduleW + 60.0f, moduleH + 60.0f);
            fillPaint(boxGradient(kModuleLeft, drawY + shadowOffset, moduleW, moduleH, 10.0f, shadowFeather,
                                   Color(0, 0, 0, shadowAlpha * alpha), Color(0, 0, 0, 0.0f)));
            fill();
            closePath();

            // Body - a subtle brushed-metal gradient rather than a flat
            // fill, shaped per def.shape (see stompboxOutline()'s comment).
            beginPath();
            stompboxOutline(kModuleLeft, drawY, moduleW, moduleH, effectiveShape);
            fillPaint(linearGradient(kModuleLeft, drawY, kModuleLeft, drawY + moduleH,
                                      Color(kColorPanel, Color(255, 255, 255), 0.05f).withAlpha(alpha),
                                      Color(kColorPanel, Color(0, 0, 0), 0.2f).withAlpha(alpha)));
            fill();
            closePath();
            beginPath();
            stompboxOutline(kModuleLeft, drawY, moduleW, moduleH, effectiveShape);
            strokeWidth(1.0f);
            strokeColor(Color(255, 255, 255, 0.07f * alpha));
            stroke();
            closePath();

            // Amp's per-Type surface texture (tweed/grille/brushed-panel -
            // see drawAmpCardTexture()'s comment) - covers the knob area
            // only, inset from the header and from the card's own edges so
            // it can't bleed past HexCut/Angled's corner chamfers. Drawn
            // after the base body fill/stroke above but before the knobs
            // below, so it reads as the card's own surface, not an overlay.
            if (isAmpCard)
            {
                drawAmpCardTexture(kModuleLeft + 6.0f, drawY + kModuleHeaderH + 2.0f,
                                    moduleW - 12.0f, moduleH - kModuleHeaderH - 18.0f,
                                    ampTypeForCard, cardAccent, alpha);
            }

            if (isLifted)
            {
                beginPath();
                stompboxOutline(kModuleLeft, drawY, moduleW, moduleH, effectiveShape);
                strokeColor(cardAccent.withAlpha(alpha));
                strokeWidth(2.5f);
                stroke();
                closePath();
            }

            // Header - a dark plate tinted with the pedal's accent (grayed
            // out via cardAccent while bypassed) rather than the old glossy
            // saturated accent bar: the color now lives in the icon badge
            // and bottom hairline, the title is light, and a stack of cards
            // reads as one calm dark rack instead of loud color blocks.
            // Drawn as the *same* full-card outline, scissored down to just
            // the header strip - so its corners automatically follow the
            // card's own shape without separate per-shape header logic.
            const Color headerTop = Color(cardAccent, Color(36, 36, 44), 0.74f);
            const Color headerBottom = Color(cardAccent, Color(24, 24, 30), 0.84f);
            const Paint headerGrad = linearGradient(kModuleLeft, drawY, kModuleLeft, drawY + kModuleHeaderH,
                                                      headerTop.withAlpha(alpha), headerBottom.withAlpha(alpha));
            // intersectScissor(), not scissor(): drawRack() already has a
            // scissor active here, bounding every card to the visible rack
            // area (see its own comment) - DPF's plain scissor() calls
            // nvgScissor(), which *replaces* the current clip rect instead
            // of narrowing it (see intersectScissor()'s doc comment in
            // DPF's NanoVG.hpp). Using it here silently discarded that
            // outer bound and re-clipped to just this header's own local
            // rect - harmless while the card was on-screen (drawY already
            // inside the visible range so the two clips coincided), but
            // once a card scrolled up past the top of the rack, drawY
            // went negative/off-screen and this header happily painted
            // there anyway, above the rack into the top bar - exactly the
            // "bleeds upward while scrolling" bug.
            save();
            intersectScissor(kModuleLeft, drawY, moduleW, kModuleHeaderH);
            beginPath();
            stompboxOutline(kModuleLeft, drawY, moduleW, moduleH, effectiveShape);
            fillPaint(headerGrad);
            fill();
            closePath();
            restore();
            beginPath();
            moveTo(kModuleLeft, drawY + kModuleHeaderH);
            lineTo(kModuleLeft + moduleW, drawY + kModuleHeaderH);
            strokeWidth(1.0f);
            strokeColor(cardAccent.withAlpha(0.35f * alpha));
            stroke();
            closePath();

            // Icon badge: a tinted rounded square carrying the pedal's glyph
            // in a lightened accent, with a hairline accent rim. The glyph
            // stays legible on the dark header for every accent (and for
            // the gray accent of a bypassed card) because icon and rim are
            // both derived from cardAccent.
            const float badgeSize = 24.0f;
            const float badgeX = kModuleLeft + 11.0f;
            const float badgeY = drawY + (kModuleHeaderH - badgeSize) * 0.5f;
            beginPath();
            roundedRect(badgeX, badgeY, badgeSize, badgeSize, 6.5f);
            fillPaint(linearGradient(badgeX, badgeY, badgeX, badgeY + badgeSize,
                                      cardAccent.withAlpha(0.30f * alpha), cardAccent.withAlpha(0.14f * alpha)));
            fill();
            closePath();
            beginPath();
            roundedRect(badgeX, badgeY, badgeSize, badgeSize, 6.5f);
            strokeWidth(1.0f);
            strokeColor(cardAccent.withAlpha(0.55f * alpha));
            stroke();
            closePath();
            const Color iconColor = Color(cardAccent, Color(255, 255, 255), 0.38f);
            if (isAmpCard)
                drawAmpHeadIcon(badgeX + badgeSize * 0.5f, badgeY + badgeSize * 0.5f, ampTypeForCard, iconColor, alpha);
            else
                drawStompIcon(badgeX + badgeSize * 0.5f, badgeY + badgeSize * 0.5f, def.icon, iconColor, alpha);

            fontSize(15.5f);
            fillColor(kColorTextPrimary.withAlpha(alpha));
            textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
            textLetterSpacing(0.3f);
            text(badgeX + badgeSize + 10.0f, drawY + kModuleHeaderH * 0.5f, def.name, nullptr);
            textLetterSpacing(0.0f);

            {
                // A neutral dark chip rather than a permanently red one - a
                // fixed bright red clashed with pedals whose own accent is
                // already in the red family (e.g. Screamer). It only turns
                // red, as a clear destructive-action cue, on hover.
                const float rx = kModuleLeft + moduleW - kRemoveSize - 12.0f;
                const float ry = drawY + (kModuleHeaderH - kRemoveSize) * 0.5f;
                const bool removeHovered = (lastMouseX >= rx - 4.0f && lastMouseX <= rx + kRemoveSize + 4.0f &&
                                             lastMouseY >= ry - 4.0f && lastMouseY <= ry + kRemoveSize + 4.0f);

                beginPath();
                circle(rx + kRemoveSize * 0.5f, ry + kRemoveSize * 0.5f, kRemoveSize * 0.5f);
                fillPaint(removeHovered
                    ? radialGradient(rx + kRemoveSize * 0.35f, ry + kRemoveSize * 0.35f, 0.5f, kRemoveSize * 0.7f,
                                      Color(kColorRemove, Color(255, 255, 255), 0.3f).withAlpha(alpha),
                                      kColorRemove.withAlpha(alpha))
                    : radialGradient(rx + kRemoveSize * 0.35f, ry + kRemoveSize * 0.35f, 0.5f, kRemoveSize * 0.7f,
                                      Color(255, 255, 255, 0.10f * alpha), Color(255, 255, 255, 0.03f * alpha)));
                fill();
                closePath();
                beginPath();
                circle(rx + kRemoveSize * 0.5f, ry + kRemoveSize * 0.5f, kRemoveSize * 0.5f);
                strokeWidth(1.0f);
                strokeColor(Color(255, 255, 255, (removeHovered ? 0.45f : 0.16f) * alpha));
                stroke();
                closePath();

                // The X is two short round-capped strokes struck through the
                // circle's geometric center. It used to be the text glyph "x"
                // nudged down a pixel, whose side bearings and baseline made
                // it sit visibly off-center inside a 16px circle; explicit
                // coordinates are always dead-center and symmetrical.
                {
                    const float rcx = rx + kRemoveSize * 0.5f;
                    const float rcy = ry + kRemoveSize * 0.5f;
                    const float arm = 2.6f;
                    lineCap(ROUND);
                    beginPath();
                    moveTo(rcx - arm, rcy - arm);
                    lineTo(rcx + arm, rcy + arm);
                    moveTo(rcx + arm, rcy - arm);
                    lineTo(rcx - arm, rcy + arm);
                    strokeWidth(1.5f);
                    strokeColor(Color(255, 255, 255, alpha * (removeHovered ? 1.0f : 0.74f)));
                    stroke();
                    closePath();
                    lineCap(BUTT);
                }

                // Bypass toggle - see drawHeaderToggle()'s comment. Same
                // rx-relative math as onMouse()'s hit test for this control.
                const float toggleX = rx - 10.0f - kHeaderToggleW;
                drawHeaderToggle(toggleX + kHeaderToggleW * 0.5f, drawY + kModuleHeaderH * 0.5f,
                                  !isBypassed, alpha);
            }
            if (def.hasEqCurve)
            {
                drawEqCurve(kModuleLeft + 16.0f, drawY + kModuleHeaderH + 6.0f,
                            moduleW - 32.0f, kKnobAreaH - 12.0f, knobAlpha);
            }
            else
            {
                const float knobCenterY = drawY + kModuleHeaderH + kKnobCenterYOffset;
                float knobX = kModuleLeft + 50.0f;
                for (size_t k = 0; k < def.knobs.size(); ++k)
                {
                    const KnobDef& knob = def.knobs[k];
                    const bool isDraggingKnob = (pedalIndex == draggingKnobPedal && static_cast<int>(k) == draggingKnobIndex);
                    const bool isEditingKnob = (pedalIndex == editingKnobPedal && static_cast<int>(k) == editingKnobIndex);
                    drawKnob(knobX, knobCenterY, knob, displayValues[knob.paramIndex], cardAccent, knobAlpha, isDraggingKnob, isEditingKnob);
                    knobX += kKnobSpacing;
                }

                if (def.hasFileLoader)
                {
                    drawFileLoaderButton(knobX, knobCenterY, def, knobAlpha);
                    drawFileStepButtons(knobX, knobCenterY, def, knobAlpha);
                    if (std::strcmp(def.stateKey, kNamModelStateKey) == 0)
                        drawMyFilesButton(knobX, knobCenterY, knobAlpha);

                    // NAM and Cabinet get the TONE3000 shortcut right next to
                    // their file loader: "I don't have a file, get me one".
                    if (isTone3000Slot(def))
                    {
                        float toneX = 0.0f, toneY = 0.0f;
                        tone3000CardButtonRect(knobX, knobCenterY, toneX, toneY);
                        drawTone3000CardButton(toneX, knobCenterY,
                                               std::strcmp(def.stateKey, kNamModelStateKey) == 0,
                                               knobAlpha);
                    }
                }
            }
    }

    // Shortens `s` with a trailing "..." so it renders no wider than
    // maxWidth at the currently active font (caller must already have
    // called fontSize()/fontFace()) - measured via textBounds() rather
    // than guessing a fixed character count, since filenames are
    // proportionally spaced and their width per character varies a lot
    // (e.g. "i" vs "W"). Shrinks one byte at a time from the end, which
    // for the ASCII/Latin-1 filenames this is used for (amp/IR capture
    // names) is exact; a multi-byte UTF-8 character straddling the cut
    // point would render as one garbled glyph right before the ellipsis,
    // a minor cosmetic edge case not worth a full UTF-8-aware truncation
    // pass here.
    std::string truncateToFit(const std::string& s, float maxWidth)
    {
        DGL_NAMESPACE::Rectangle<float> bounds;
        if (textBounds(0.0f, 0.0f, s.c_str(), nullptr, bounds) <= maxWidth)
            return s;

        static constexpr const char* kEllipsis = "...";
        std::string truncated = s;
        while (!truncated.empty())
        {
            truncated.pop_back();
            const std::string attempt = truncated + kEllipsis;
            if (textBounds(0.0f, 0.0f, attempt.c_str(), nullptr, bounds) <= maxWidth)
                return attempt;
        }
        return kEllipsis;
    }

    // The "Load..." button on a file-loader pedal card (Cabinet or NAM) -
    // shows the loaded file's name once one has been picked, or def's own
    // fileLoaderLabel invitation otherwise (the two load different kinds
    // of files, so this isn't one hardcoded string for both). Long
    // filenames (NAM capture names in particular routinely run 40+
    // characters - gear name, mic, settings all crammed in) get truncated
    // with an ellipsis rather than overflowing past the button into
    // whatever's drawn next to it - see truncateToFit() above.
    void drawFileLoaderButton(float x, float centerY, const PedalDef& def, float alpha)
    {
        const float y = centerY - kFileLoaderH * 0.5f;
        const float w = kFileLoaderW;

        std::string label = def.fileLoaderLabel;
        bool loaded = false;
        const auto it = stateValues.find(def.stateKey != nullptr ? def.stateKey : "");
        if (it != stateValues.end() && !it->second.empty())
        {
            label = std::filesystem::path(it->second).filename().string();
            loaded = true;
        }

        save();
        globalAlpha(alpha);

        // Subtle recessed slot rather than a second glossy button: empty it
        // stays quiet and neutral; once a file is loaded its rim picks up
        // the pedal's accent and a small lit LED dot on the left confirms
        // the slot is populated (the thing that used to be easy to miss
        // after a TONE3000 download landed the file).
        beginPath();
        roundedRect(x, y, w, kFileLoaderH, 7.0f);
        fillPaint(linearGradient(x, y, x, y + kFileLoaderH,
                                  Color(255, 255, 255, loaded ? 0.075f : 0.05f),
                                  Color(0, 0, 0, loaded ? 0.22f : 0.12f)));
        fill();
        closePath();
        beginPath();
        roundedRect(x, y, w, kFileLoaderH, 7.0f);
        strokeWidth(1.0f);
        strokeColor(loaded ? Color(def.accent, Color(255, 255, 255), 0.15f).withAlpha(0.60f)
                            : Color(255, 255, 255, 0.14f));
        stroke();
        closePath();

        if (loaded)
        {
            // LED dot on the left + left-aligned filename (centered text read
            // awkwardly next to a dot / long capture names).
            beginPath();
            circle(x + 11.5f, centerY, 3.2f);
            fillColor(Color(def.accent, Color(255, 255, 255), 0.3f));
            fill();
            closePath();

            fontSize(11.5f);
            fillColor(kColorTextPrimary);
            textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
            const std::string fitted = truncateToFit(label, w - 19.5f - 8.0f);
            text(x + 19.5f, centerY, fitted.c_str(), nullptr);
        }
        else
        {
            // A tiny "download into a tray" glyph plus the placeholder, so
            // the empty state still reads as a button.
            const Color glyphColor = kColorTextMuted;
            beginPath();
            moveTo(x + 15.5f, centerY - 4.8f);
            lineTo(x + 15.5f, centerY + 0.8f);
            strokeWidth(1.4f);
            strokeColor(glyphColor);
            stroke();
            closePath();
            beginPath();
            moveTo(x + 12.4f, centerY - 1.4f);
            lineTo(x + 15.5f, centerY + 1.8f);
            lineTo(x + 18.6f, centerY - 1.4f);
            strokeWidth(1.4f);
            strokeColor(glyphColor);
            stroke();
            closePath();
            beginPath();
            moveTo(x + 9.5f, centerY + 3.4f);
            lineTo(x + 9.5f, centerY + 5.6f);
            lineTo(x + 21.5f, centerY + 5.6f);
            lineTo(x + 21.5f, centerY + 3.4f);
            strokeWidth(1.4f);
            strokeColor(glyphColor);
            stroke();
            closePath();

            fontSize(10.8f);
            fillColor(kColorTextMuted);
            textAlign(ALIGN_LEFT | ALIGN_MIDDLE);
            const std::string fitted = truncateToFit(label, w - 25.0f - 8.0f);
            text(x + 25.0f, centerY, fitted.c_str(), nullptr);
        }
        restore();
    }

    void drawKnob(float cx, float cy, const KnobDef& knob, float value, const Color& accent, float alpha, bool isDragging, bool isEditing)
    {
        const float t = (value - knob.minVal) / (knob.maxVal - knob.minVal);
        const float startAngle = 0.75f * static_cast<float>(M_PI);
        const float endAngle   = 2.25f * static_cast<float>(M_PI);
        const float valueAngle = startAngle + t * (endAngle - startAngle);

        // Soft contact shadow for a bit of depth under the pot.
        beginPath();
        circle(cx, cy + 3.0f, kKnobRadius + 9.0f);
        fillPaint(radialGradient(cx, cy + 3.0f, kKnobRadius * 0.5f, kKnobRadius + 9.0f,
                                  Color(0, 0, 0, 0.45f * alpha), Color(0, 0, 0, 0.0f)));
        fill();
        closePath();

        // Detent ticks around the travel arc, like a real potentiometer.
        for (int i = 0; i < 11; ++i)
        {
            const float a = startAngle + (static_cast<float>(i) / 10.0f) * (endAngle - startAngle);
            beginPath();
            moveTo(cx + std::cos(a) * (kKnobRadius + 3.0f), cy + std::sin(a) * (kKnobRadius + 3.0f));
            lineTo(cx + std::cos(a) * (kKnobRadius + 6.0f), cy + std::sin(a) * (kKnobRadius + 6.0f));
            strokeWidth(1.4f);
            strokeColor(kColorTextMuted.withAlpha(0.35f * alpha));
            stroke();
            closePath();
        }

        // Track groove.
        beginPath();
        arc(cx, cy, kKnobRadius, startAngle, endAngle, CW);
        strokeColor(kColorKnobTrack.withAlpha(alpha));
        strokeWidth(5.0f);
        stroke();
        closePath();

        // Value arc, with a faint glow behind it in the pedal's accent color.
        beginPath();
        arc(cx, cy, kKnobRadius, startAngle, valueAngle, CW);
        strokeColor(accent.withAlpha(0.35f * alpha));
        strokeWidth(9.0f);
        stroke();
        closePath();
        beginPath();
        arc(cx, cy, kKnobRadius, startAngle, valueAngle, CW);
        strokeColor(accent.withAlpha(alpha));
        strokeWidth(5.0f);
        stroke();
        closePath();

        // Glossy metal face.
        beginPath();
        circle(cx, cy, kKnobRadius - 7.0f);
        fillPaint(radialGradient(cx - kKnobRadius * 0.35f, cy - kKnobRadius * 0.4f, 1.0f, kKnobRadius * 1.1f,
                                  Color(kColorPanel, Color(255, 255, 255), 0.22f).withAlpha(alpha),
                                  Color(kColorPanel, Color(0, 0, 0), 0.25f).withAlpha(alpha)));
        fill();
        closePath();
        beginPath();
        circle(cx, cy, kKnobRadius - 7.0f);
        strokeWidth(1.0f);
        strokeColor(Color(0, 0, 0, 0.35f * alpha));
        stroke();
        closePath();

        // Pointer, with a small witness-mark dot at the tip.
        const float pointerInner = kKnobRadius * 0.35f;
        const float pointerOuter = kKnobRadius - 9.0f;
        beginPath();
        moveTo(cx + std::cos(valueAngle) * pointerInner, cy + std::sin(valueAngle) * pointerInner);
        lineTo(cx + std::cos(valueAngle) * pointerOuter, cy + std::sin(valueAngle) * pointerOuter);
        strokeColor(Color(255, 255, 255, 0.9f * alpha));
        strokeWidth(2.2f);
        lineCap(ROUND);
        stroke();
        lineCap(BUTT);
        closePath();
        beginPath();
        circle(cx + std::cos(valueAngle) * pointerOuter, cy + std::sin(valueAngle) * pointerOuter, 2.2f);
        fillColor(Color(255, 255, 255, 0.9f * alpha));
        fill();
        closePath();

        // Label above the knob.
        fontSize(10.5f);
        fillColor(kColorTextMuted.withAlpha(alpha));
        textAlign(ALIGN_CENTER | ALIGN_BOTTOM);
        textLetterSpacing(0.4f);
        text(cx, cy - kKnobRadius - 6.0f, knob.label, nullptr);
        textLetterSpacing(0.0f);

        // Value readout - always visible (not just while dragging), brightens
        // in the pedal's accent color while actively being adjusted, and
        // turns into a live text field while a manual value is being typed.
        std::string valueText;
        if (isEditing)
        {
            valueText = knobEditBuffer + "|";
        }
        else
        {
            char buf[32];
            formatKnobValue(knob, value, buf, sizeof(buf));
            valueText = buf;
        }

        const bool highlighted = isDragging || isEditing;
        const float chipY = cy + kKnobRadius + kValueChipGap;
        const float chipX = cx - kValueChipW * 0.5f;

        beginPath();
        roundedRect(chipX, chipY, kValueChipW, kValueChipH, 4.0f);
        fillColor((isEditing ? kColorBackground : kColorTooltipBg).withAlpha(alpha));
        fill();
        closePath();
        beginPath();
        roundedRect(chipX, chipY, kValueChipW, kValueChipH, 4.0f);
        strokeWidth(1.0f);
        strokeColor((highlighted ? accent : Color(70, 70, 82)).withAlpha((highlighted ? 0.9f : 0.5f) * alpha));
        stroke();
        closePath();

        fontSize(11.5f);
        fillColor((isEditing ? kColorTextPrimary : (isDragging ? Color(accent, Color(255, 255, 255), 0.4f) : accent)).withAlpha(alpha));
        textAlign(ALIGN_CENTER | ALIGN_MIDDLE);
        text(cx, chipY + kValueChipH * 0.5f, valueText.c_str(), nullptr);
    }

    float paramValues[kParamCount];
    float displayValues[kParamCount];
    float moduleAlpha[kPedalDefCount];
    bool moduleRemoving[kPedalDefCount];
    std::chrono::steady_clock::time_point lastFrameTime;

    float lastMouseX = -1.0f;
    float lastMouseY = -1.0f;

    // Per-card visual offset (pixels) from its layout slot - see
    // shiftModuleOffsetsAfterReflow() and drawRack(). Eased to zero in
    // uiIdle() so reordered cards glide rather than jump.
    float moduleAnimOffset[kPedalDefCount];
    // Card currently gliding from the release point into its slot after a
    // drag (gets the lifted shadow/rim until its offset reaches zero).
    int settlingModuleIndex = -1;

    // Press on a card body that may still turn into a reorder drag. Until
    // the pointer travels past kDragThreshold nothing moves and no edit
    // gesture is open; see onMouse()/onMotion()/beginModuleDrag().
    int pendingModuleDragIndex = -1;
    float pendingModuleDragStartX = 0.0f;
    float pendingModuleDragStartY = 0.0f;
    float pendingModuleDragCardStartY = 0.0f;

    int draggingModuleIndex = -1;
    float dragModuleGrabOffsetY = 0.0f;
    float dragModuleCurrentY = 0.0f;

    int draggingKnobPedal = -1;
    int draggingKnobIndex = -1;
    float draggingKnobStartY = 0.0f;
    float draggingKnobStartValue = 0.0f;

    // Which EQ band (0/1/2 into kEqBands, -1 = none) is currently being
    // dragged on the EQ curve graph - see drawEqCurve()/onMouse()/
    // onMotion(). Relative-delta dragging, same convention as the knobs
    // above (not the point jumping to snap under the cursor), just across
    // two axes (Freq log-mapped, Gain linear) instead of one.
    int eqDraggingBand = -1;
    float eqDragStartX = 0.0f, eqDragStartY = 0.0f;
    float eqDragStartFreq = 0.0f, eqDragStartGainDB = 0.0f;

    int editingKnobPedal = -1;
    int editingKnobIndex = -1;
    std::string knobEditBuffer;
    // True until the first keystroke of an edit: the buffer starts out
    // holding the knob's current value, and the first typed character is
    // meant to replace it rather than append to it - double-clicking a knob
    // and typing "2.5" should give 2.5, not "1.02.5" clamped back to 1.0.
    // That is the "field is selected" convention every DAW's own value
    // editor uses.
    bool knobEditFresh = false;

    // Double-click-to-type state for the knob last pressed - see
    // knobDoubleClicked(). steady_clock rather than the MouseEvent's own
    // time field, which some hosts leave at 0.
    int lastKnobClickPedal = -1;
    int lastKnobClickIndex = -1;
    std::chrono::steady_clock::time_point lastKnobClickTime{};
    bool knobDragMoved = false;

    // Which scrollbar is being dragged, if any: 0 = none, 1 = the rack's,
    // 2 = the palette list's. scrollbarDragGrabOffset is how far down the
    // thumb the press landed, so the thumb doesn't jump under the cursor
    // when the drag starts.
    int draggingScrollbar = 0;
    float scrollbarDragGrabOffset = 0.0f;

    int paletteDraggingPedal = -1;
    bool paletteDragMoved = false;
    float paletteDragStartX = 0.0f, paletteDragStartY = 0.0f;
    float paletteDragCurrentX = 0.0f, paletteDragCurrentY = 0.0f;

    float scrollOffset = 0.0f;
    // Same idea as scrollOffset above, but for the palette's own pedal
    // list (kPaletteRows) - the two scroll independently since they're
    // separate columns with separate content heights.
    float paletteScrollOffset = 0.0f;

    bool presetDropdownOpen = false;
    float presetMenuScroll = 0.0f;
    float dropdownAnim = 0.0f;
    std::string activePresetName = "Pristine Clean";

    bool savingPreset = false;
    std::string nameInputBuffer;
    // Click-to-focus/select-all text editing state for the name field. The
    // field is always focused while the modal is open (there's nothing else
    // to focus), but keeping the caret and selection explicit is what makes
    // it feel like a real text box instead of a static label.
    bool presetNameSelectAll = false;
    std::size_t presetNameCaret = 0;
    float presetNameCaretTimer = 0.0f;
    bool presetNameCaretOn = true;

    // Standalone-only audio panel (see StandaloneAudio.hpp). The button is
    // hidden entirely in plugin builds, where the weak fallbacks report
    // unavailable.
    bool standaloneAudioAvailable = false;
    bool audioSettingsOpen = false;
    std::vector<std::string> audioInputOptions;
    std::vector<std::string> audioOutputOptions;
    int audioInputIndex = 0;
    int audioOutputIndex = 0;
    std::string audioSettingsMessage;
    bool audioSettingsMessageIsError = false;
    std::chrono::steady_clock::time_point audioSettingsNextRefresh{};

    // Standalone-only update checker (see UpdateChecker.hpp). `standaloneApp`
    // gates both the network check and the top-bar button, so plugin builds
    // behave exactly as before. The Checker owns its worker threads; the UI
    // only ever reads copies of its state in uiIdle() and the modal.
    bool standaloneApp = false;
    // Standalone native audio starts output-only and opens the input only
    // when asked (see uiIdle()). `audioInputRequested` makes the first ask
    // happen once; `audioInputAttemptsLeft` covers a few delayed retries
    // when the device or its permission isn't ready yet.
    bool audioInputRequested = false;
    int audioInputAttemptsLeft = 0;
    std::chrono::steady_clock::time_point nextAudioInputAttempt{};
    AmpForgeUpdate::Checker updateChecker;
    AmpForgeUpdate::UpdateInfo updateInfo;
    AmpForgeUpdate::InstallResult updateInstall;
    std::uint64_t updateSeenRevision = 0;
    std::uint64_t updateInstallSeenRevision = 0;
    bool updateDialogOpen = false;

    // TONE3000 integration (see Tone3000.hpp). The client owns the network
    // worker; the UI only ever reads snapshots, so opening the dialog or
    // polling in uiIdle() never blocks a frame. `tone3000Kind` is the slot the
    // dialog is filling, `tone3000AppliedPath` stops uiIdle() from pushing the
    // same downloaded file into the slot twice.
    AmpForgeTone3000::Client tone3000Client;
    AmpForgeTone3000::Snapshot tone3000State;
    std::uint64_t tone3000SeenRevision = 0;
    bool tone3000Open = false;
    int tone3000Tab = 0; // 0 = Browse, 1 = Library
    AmpForgeTone3000::AssetKind tone3000Kind = AmpForgeTone3000::AssetKind::Nam;
    std::vector<AmpForgeTone3000::LibraryEntry> tone3000Library;
    int tone3000LibraryFilter = 0; // 0 = All, 1 = NAM, 2 = IR
    std::string libraryFolder;     // only show this folder; empty = all
    bool libraryFolderListOpen = false;
    std::vector<std::string> stepFiles; // the list the last file was loaded from, for previous/next
    bool librarySubfolders = true; // a folder also shows what is inside its subfolders
    bool libraryFromCard = false;  // opened with "My files", not "TONE3000"
    std::future<std::string> pickedFolder;
    std::chrono::steady_clock::time_point libraryClickTime;
    int tone3000Selected = -1;
    float tone3000LibraryScroll = 0.0f;
    float tone3000ModelScroll = 0.0f;
    std::string tone3000DetailsNote;
    std::string tone3000AppliedPath;
    std::chrono::steady_clock::time_point tone3000NextLibraryScan{};

    // Hit region published by drawStatusSidebar() for its "Details" link, so
    // the click target is exactly the text that was drawn.
    bool namDetailsVisible = false;
    float namDetailsX = 0.0f, namDetailsY = 0.0f, namDetailsW = 0.0f, namDetailsH = 0.0f;

    float saveToastAlpha = 0.0f;
    std::string saveToastText;

    std::vector<CustomPreset> customPresets;
    // Set when user_presets.txt / factory_overrides.txt names a format
    // version this build doesn't understand (see the format comment near
    // CustomPreset). That file is then left completely untouched: loading
    // still produces an in-memory list for this session, but save calls
    // refuse to overwrite it so a newer build's data can't be downgraded.
    bool customPresetsReadOnly = false;
    bool factoryOverridesReadOnly = false;

    // Lets a factory preset (kPresets, compiled-in and otherwise read-only)
    // be "edited" and "deleted" from this UI without touching the binary:
    // factoryOverrides holds same-named replacement values that
    // factoryPresetValues() checks first whenever a factory row is loaded
    // (see saveFactoryOverride()/deleteActiveFactoryPreset() below), and
    // hiddenFactoryPresets holds names hidden from the dropdown entirely
    // (see visibleFactoryIndices()) - both persisted the same way
    // customPresets is, and both fully reversible (an override can be
    // reverted, a hidden name restored), since the factory data itself
    // never actually goes anywhere.
    std::vector<CustomPreset> factoryOverrides;
    std::vector<std::string> hiddenFactoryPresets;

    // A/B comparison - two full parameter snapshots (plus which preset name
    // each is under, below) the user can flip between instantly (see
    // switchABSlot()). UI-only: there's no DSP or parameter involved,
    // applyValuesArray() (already used for presets) is what actually pushes
    // a snapshot's values back into the chain.
    char abActiveSlot = 'A';
    bool abHasSnapshotA = false, abHasSnapshotB = false;
    float abSnapshotA[kParamCount] = {};
    float abSnapshotB[kParamCount] = {};
    // Which preset name each slot is currently under - lets Save give A and
    // B genuinely distinct identities instead of both silently sharing the
    // one activePresetName regardless of which slot is actually active.
    // Kept correct by switchABSlot(), which captures the current
    // activePresetName into the slot being left on every switch.
    std::string abPresetNameA = "Pristine Clean";
    std::string abPresetNameB = "Pristine Clean";

    // Local mirror of DPF State key/value pairs (currently just the
    // Cabinet block's loaded IR path), kept in sync via stateChanged().
    std::map<std::string, std::string> stateValues;

    // The currently loaded NAM model's architecture name, as read straight
    // out of the .nam file by readNamArchitecture() - see stateChanged()'s
    // kNamModelStateKey branch. Empty means either no model has been
    // picked yet or the last pick didn't look like a valid .nam file.
    std::string namArchitecture;

    DISTRHO_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ChainUI)
};

UI* createUI()
{
    return new ChainUI();
}

END_NAMESPACE_DISTRHO
