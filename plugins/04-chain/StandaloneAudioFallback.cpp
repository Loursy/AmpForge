/*
 * AmpForge - weak fallbacks for the standalone audio settings bridge.
 *
 * Compiled into the shared UI library, which is linked into the DAW plugins
 * as well as the standalone executable. Every function here is weak, so the
 * strong implementations in StandaloneAudioHooks.cpp (linked only into the
 * standalone executable) replace them there. In a plugin build these remain
 * in effect and simply report "not available" - the UI then hides the
 * Settings button entirely instead of trying to talk to a JACK server behind
 * the host's back.
 */

#include "StandaloneAudio.hpp"

extern "C" {

AMPFORGE_STANDALONE_WEAK bool ampforgeStandaloneAudioAvailable()
{
    return false;
}

AMPFORGE_STANDALONE_WEAK bool ampforgeStandaloneApp()
{
    return false;
}

AMPFORGE_STANDALONE_WEAK int ampforgeStandaloneAudioGetBufferSize()
{
    return 0;
}

AMPFORGE_STANDALONE_WEAK int ampforgeStandaloneAudioGetSampleRate()
{
    return 0;
}

AMPFORGE_STANDALONE_WEAK bool ampforgeStandaloneAudioSetBufferSize(int)
{
    return false;
}

AMPFORGE_STANDALONE_WEAK bool ampforgeStandaloneAudioSetSampleRate(int)
{
    return false;
}

AMPFORGE_STANDALONE_WEAK int ampforgeStandaloneAudioGetInputPortCount()
{
    return 0;
}

AMPFORGE_STANDALONE_WEAK const char* ampforgeStandaloneAudioGetInputPortName(int)
{
    return nullptr;
}

AMPFORGE_STANDALONE_WEAK const char* ampforgeStandaloneAudioGetInputPort()
{
    return "";
}

AMPFORGE_STANDALONE_WEAK bool ampforgeStandaloneAudioSetInputPort(const char*)
{
    return false;
}

AMPFORGE_STANDALONE_WEAK int ampforgeStandaloneAudioGetOutputPortCount()
{
    return 0;
}

AMPFORGE_STANDALONE_WEAK const char* ampforgeStandaloneAudioGetOutputPortName(int)
{
    return nullptr;
}

AMPFORGE_STANDALONE_WEAK const char* ampforgeStandaloneAudioGetOutputPort()
{
    return "";
}

AMPFORGE_STANDALONE_WEAK bool ampforgeStandaloneAudioSetOutputPort(const char*)
{
    return false;
}

AMPFORGE_STANDALONE_WEAK const char* ampforgeStandaloneAudioGetOutputName()
{
    return "";
}

AMPFORGE_STANDALONE_WEAK const char* ampforgeStandaloneAudioGetInputName()
{
    return "";
}

AMPFORGE_STANDALONE_WEAK void ampforgeStandaloneAudioReopened()
{
}

AMPFORGE_STANDALONE_WEAK void ampforgeStandaloneAudioRefresh()
{
}

} // extern "C"
