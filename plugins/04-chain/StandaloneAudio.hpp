/*
 * AmpForge - standalone audio settings bridge
 *
 * The DSP and UI code is built once and linked into every format (VST3,
 * LV2, CLAP and the standalone JACK/native executable). Only the standalone
 * executable actually owns the audio device, so these hooks are implemented
 * there (StandaloneAudioHooks.cpp) and are deliberately weak here: in a
 * plugin build the fallbacks in StandaloneAudioFallback.cpp are what the UI
 * sees, so a plugin loaded into a DAW can never reach into (or start) a JACK
 * server behind the host's back.
 *
 * Everything returns plain values/names (never a jack_client_t) so the UI
 * side doesn't have to include DPF's private jackbridge headers.
 */

#ifndef AMPFORGE_STANDALONE_AUDIO_HPP_INCLUDED
#define AMPFORGE_STANDALONE_AUDIO_HPP_INCLUDED

#if defined(__GNUC__) || defined(__clang__)
# define AMPFORGE_STANDALONE_WEAK __attribute__((weak))
#else
# define AMPFORGE_STANDALONE_WEAK
#endif

extern "C" {

// True in a standalone build that can talk to a real JACK/PipeWire server,
// false in every plugin build and on platforms the bridge doesn't cover. Lets
// the UI decide whether showing an "Audio" settings button makes sense at all.
bool ampforgeStandaloneAudioAvailable() AMPFORGE_STANDALONE_WEAK;

// True in the standalone executable on *every* platform (including macOS,
// where the audio bridge above is Linux-only). The UI uses this to decide
// whether to check for updates - DAW plugins must never reach out to the
// network on their own.
bool ampforgeStandaloneApp() AMPFORGE_STANDALONE_WEAK;

// Current server values (0 when unavailable).
int ampforgeStandaloneAudioGetBufferSize() AMPFORGE_STANDALONE_WEAK;
int ampforgeStandaloneAudioGetSampleRate() AMPFORGE_STANDALONE_WEAK;

// Ask the audio server to change these. Returns false when the running
// backend can't do it (e.g. a plain JACK server fixes its sample rate at
// startup; PipeWire can change both through its metadata).
bool ampforgeStandaloneAudioSetBufferSize(int frames) AMPFORGE_STANDALONE_WEAK;
bool ampforgeStandaloneAudioSetSampleRate(int rate) AMPFORGE_STANDALONE_WEAK;

// Physical/available source ports that can feed AmpForge's audio input.
int ampforgeStandaloneAudioGetInputPortCount() AMPFORGE_STANDALONE_WEAK;
const char* ampforgeStandaloneAudioGetInputPortName(int index) AMPFORGE_STANDALONE_WEAK;
// Currently connected source, or an empty string when unconnected.
const char* ampforgeStandaloneAudioGetInputPort() AMPFORGE_STANDALONE_WEAK;
// `name == nullptr`/"" disconnects the input.
bool ampforgeStandaloneAudioSetInputPort(const char* name) AMPFORGE_STANDALONE_WEAK;

// Same idea for the destination AmpForge's audio output feeds.
int ampforgeStandaloneAudioGetOutputPortCount() AMPFORGE_STANDALONE_WEAK;
const char* ampforgeStandaloneAudioGetOutputPortName(int index) AMPFORGE_STANDALONE_WEAK;
const char* ampforgeStandaloneAudioGetOutputPort() AMPFORGE_STANDALONE_WEAK;
bool ampforgeStandaloneAudioSetOutputPort(const char* name) AMPFORGE_STANDALONE_WEAK;

// Re-scans ports/connections (called periodically while the panel is open,
// so devices appearing/disappearing outside the app show up here too).
void ampforgeStandaloneAudioRefresh() AMPFORGE_STANDALONE_WEAK;

// Name of the output AmpForge is playing through, for the settings panel: the
// connected JACK/PipeWire port on Linux, the default output device on macOS.
// Empty when it isn't known (Windows, and every plugin build).
const char* ampforgeStandaloneAudioGetOutputName() AMPFORGE_STANDALONE_WEAK;

// Same for the input device. macOS only, empty elsewhere.
const char* ampforgeStandaloneAudioGetInputName() AMPFORGE_STANDALONE_WEAK;

// Call after the native audio backend reopened its devices: it picks up the
// current defaults again, so the remembered names are stale.
void ampforgeStandaloneAudioReopened() AMPFORGE_STANDALONE_WEAK;

} // extern "C"

#endif // AMPFORGE_STANDALONE_AUDIO_HPP_INCLUDED
