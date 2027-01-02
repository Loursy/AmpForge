/*
 * AmpForge - standalone audio settings bridge implementation.
 *
 * Linked only into the standalone (JACK / native audio) executable, where
 * these strong definitions replace the weak "not available" fallbacks in
 * StandaloneAudioFallback.cpp. It opens a second, otherwise unused JACK
 * client just to ask the server about - and change - the things a plugin
 * normally has no business touching: buffer size, sample rate, and which
 * physical ports AmpForge is patched to.
 *
 * Keeping this in its own executable-only translation unit means the
 * plugin formats never see a JACK dependency and never accidentally poke a
 * server running behind a DAW's back.
 *
 * Deliberately does NOT go through DPF's jackbridge layer: when no JACK
 * server is present, jackbridge transparently falls back to a private
 * RtAudio stream. A second "client" opened that way would be a second audio
 * stream rather than a view of the one AmpForge is already running, so
 * buffer/sample-rate changes would silently affect the wrong stream (and a
 * second attempt to open the same device can fail outright). dlopen()ing
 * libjack directly guarantees we only ever talk to a real server - jackd or
 * PipeWire's JACK layer - and the Settings button simply stays hidden on
 * systems that have neither.
 */

#include "StandaloneAudio.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#if defined(__linux__)
# include <dlfcn.h>
#elif defined(__APPLE__)
# include <CoreAudio/CoreAudio.h>
#endif

namespace {

// Opaque handles are needed by the cross-platform bridge struct below even
// when the Linux-only loader is compiled out.
typedef struct _jack_client jack_client_t;
typedef struct _jack_port jack_port_t;

// Port direction flags are used by the platform-neutral port collection
// below, so keep them available on every platform.
constexpr unsigned long kJackPortIsInput  = 0x1;
constexpr unsigned long kJackPortIsOutput = 0x2;

#if defined(__linux__)

// Minimal subset of the JACK ABI needed by the panel. Kept local so this
// file doesn't need to include DPF's (or the system's) JACK headers, and so
// the plugin formats never pick up a link-time JACK dependency.
typedef unsigned int jack_nframes_t;
typedef unsigned int jack_options_t;
typedef int jack_status_t;

constexpr jack_options_t kJackNoStartServer = 0x01;
constexpr const char* kJackAudioType = "32 bit float mono audio";

struct JackApi
{
    void* lib = nullptr;

    jack_client_t* (*client_open)(const char*, jack_options_t, jack_status_t*, ...) = nullptr;
    int (*client_close)(jack_client_t*) = nullptr;
    jack_nframes_t (*get_sample_rate)(jack_client_t*) = nullptr;
    jack_nframes_t (*get_buffer_size)(jack_client_t*) = nullptr;
    int (*set_buffer_size)(jack_client_t*, jack_nframes_t) = nullptr;
    const char** (*get_ports)(jack_client_t*, const char*, const char*, unsigned long) = nullptr;
    jack_port_t* (*port_by_name)(jack_client_t*, const char*) = nullptr;
    const char** (*port_get_all_connections)(jack_client_t*, const jack_port_t*) = nullptr;
    void (*free_)(void*) = nullptr;
    int (*connect_)(jack_client_t*, const char*, const char*) = nullptr;
    int (*disconnect_)(jack_client_t*, const char*, const char*) = nullptr;
};

JackApi& api()
{
    static JackApi a;
    return a;
}

bool loadApi()
{
    JackApi& a = api();
    if (a.lib != nullptr)
        return true;

    // pipewire-jack / jackd2 install the versioned soname; the unversioned
    // one only exists in -devel packages, so try it second.
    a.lib = dlopen("libjack.so.0", RTLD_NOW | RTLD_LOCAL);
    if (a.lib == nullptr)
        a.lib = dlopen("libjack.so", RTLD_NOW | RTLD_LOCAL);
    if (a.lib == nullptr)
        return false;

    auto sym = [&a](const char* name) -> void*
    {
        return dlsym(a.lib, name);
    };

    a.client_open = reinterpret_cast<decltype(a.client_open)>(sym("jack_client_open"));
    a.client_close = reinterpret_cast<decltype(a.client_close)>(sym("jack_client_close"));
    a.get_sample_rate = reinterpret_cast<decltype(a.get_sample_rate)>(sym("jack_get_sample_rate"));
    a.get_buffer_size = reinterpret_cast<decltype(a.get_buffer_size)>(sym("jack_get_buffer_size"));
    a.set_buffer_size = reinterpret_cast<decltype(a.set_buffer_size)>(sym("jack_set_buffer_size"));
    a.get_ports = reinterpret_cast<decltype(a.get_ports)>(sym("jack_get_ports"));
    a.port_by_name = reinterpret_cast<decltype(a.port_by_name)>(sym("jack_port_by_name"));
    a.port_get_all_connections = reinterpret_cast<decltype(a.port_get_all_connections)>(sym("jack_port_get_all_connections"));
    a.free_ = reinterpret_cast<decltype(a.free_)>(sym("jack_free"));
    a.connect_ = reinterpret_cast<decltype(a.connect_)>(sym("jack_connect"));
    a.disconnect_ = reinterpret_cast<decltype(a.disconnect_)>(sym("jack_disconnect"));

    if (a.client_open == nullptr || a.client_close == nullptr ||
        a.get_sample_rate == nullptr || a.get_buffer_size == nullptr ||
        a.set_buffer_size == nullptr || a.get_ports == nullptr ||
        a.port_by_name == nullptr || a.port_get_all_connections == nullptr ||
        a.free_ == nullptr || a.connect_ == nullptr || a.disconnect_ == nullptr)
    {
        dlclose(a.lib);
        a = JackApi();
        return false;
    }

    return true;
}

#endif // __linux__

#if defined(__APPLE__)
std::string defaultDeviceName(AudioObjectPropertySelector which)
{
    AudioObjectPropertyAddress address = { which,
                                           kAudioObjectPropertyScopeGlobal, 0 };
    AudioDeviceID device = kAudioObjectUnknown;
    UInt32 size = sizeof(device);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, nullptr, &size, &device) != noErr ||
        device == kAudioObjectUnknown)
        return std::string();

    address.mSelector = kAudioObjectPropertyName;
    CFStringRef name = nullptr;
    size = sizeof(name);
    if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &name) != noErr || name == nullptr)
        return std::string();

    char buffer[256] = {};
    const bool ok = CFStringGetCString(name, buffer, sizeof(buffer), kCFStringEncodingUTF8);
    CFRelease(name);
    return ok ? std::string(buffer) : std::string();
}

// DPF opens the default devices once and doesn't follow later changes, so
// remember what they were then. Reset when the devices are opened again.
struct OpenedDevices
{
    std::string outputName = defaultDeviceName(kAudioHardwarePropertyDefaultOutputDevice);
    std::string inputName = defaultDeviceName(kAudioHardwarePropertyDefaultInputDevice);
};

OpenedDevices& openedDevices()
{
    static OpenedDevices devices;
    return devices;
}
#endif

struct AudioBridge
{
    bool opened = false;
    bool ok = false;
    jack_client_t* client = nullptr;
    std::vector<std::string> inputs;
    std::vector<std::string> outputs;
    std::string input;
    std::string output;
};

AudioBridge& bridge()
{
    static AudioBridge b;
    return b;
}

#if defined(__linux__)
bool endsWith(const std::string& s, const char* suffix)
{
    const std::string suf(suffix);
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

bool isOurClientPort(const std::string& portName)
{
    // The settings client itself has no ports; this is about excluding
    // AmpForge's own audio_in_1/audio_out_1 from the device lists.
    return portName.compare(0, 8, "AmpForge") == 0;
}
#endif

bool ensureOpen()
{
    AudioBridge& b = bridge();
    if (b.opened)
        return b.ok;

    b.opened = true;

#if defined(__linux__)
    if (!loadApi())
        return false;

    b.client = api().client_open("AmpForge Audio Settings", kJackNoStartServer, nullptr);
    b.ok = (b.client != nullptr);
#endif

    return b.ok;
}

#if defined(__linux__)
void freePortList(const char** ports)
{
    if (ports != nullptr)
        api().free_(const_cast<char**>(ports));
}
#endif
void collectPorts(std::vector<std::string>& list, unsigned long flags)
{
    list.clear();

    AudioBridge& b = bridge();
    if (!b.ok || b.client == nullptr)
        return;

#if defined(__linux__)
    const char** ports = api().get_ports(b.client, nullptr, kJackAudioType, flags);
    if (ports == nullptr)
        return;

    for (int i = 0; ports[i] != nullptr; ++i)
    {
        const std::string name(ports[i]);
        if (!isOurClientPort(name))
            list.push_back(name);
    }

    freePortList(ports);
#else
    (void)flags;
#endif
}

std::string ownPortName(const char* shortSuffix)
{
    AudioBridge& b = bridge();
    if (!b.ok || b.client == nullptr)
        return std::string();

#if defined(__linux__)
    const char** ports = api().get_ports(b.client, "AmpForge*", kJackAudioType, 0);
    if (ports == nullptr)
        return std::string();

    std::string result;
    for (int i = 0; ports[i] != nullptr; ++i)
    {
        const std::string name(ports[i]);
        if (endsWith(name, shortSuffix))
        {
            result = name;
            break;
        }
    }

    freePortList(ports);
    return result;
#else
    (void)shortSuffix;
    return std::string();
#endif
}

std::string firstConnection(const std::string& portName)
{
    AudioBridge& b = bridge();
    if (portName.empty() || !b.ok || b.client == nullptr)
        return std::string();

#if defined(__linux__)
    jack_port_t* const port = api().port_by_name(b.client, portName.c_str());
    if (port == nullptr)
        return std::string();

    const char** const connections = api().port_get_all_connections(b.client, port);
    if (connections == nullptr)
        return std::string();

    std::string result;
    if (connections[0] != nullptr)
        result = connections[0];

    freePortList(connections);
    return result;
#else
    return std::string();
#endif
}

void refreshLocked()
{
    AudioBridge& b = bridge();

    b.inputs.clear();
    b.outputs.clear();
    b.input.clear();
    b.output.clear();

    if (!ensureOpen())
        return;

    collectPorts(b.inputs, kJackPortIsOutput);
    collectPorts(b.outputs, kJackPortIsInput);

    b.input = firstConnection(ownPortName(":audio_in_1"));
    b.output = firstConnection(ownPortName(":audio_out_1"));
}

bool setPort(bool input, const char* name)
{
    if (!ensureOpen())
        return false;

#if defined(__linux__)
    AudioBridge& b = bridge();
    const std::string own = ownPortName(input ? ":audio_in_1" : ":audio_out_1");
    if (own.empty())
        return false;

    jack_port_t* const port = api().port_by_name(b.client, own.c_str());
    if (port == nullptr)
        return false;

    // Replace whatever is currently patched rather than layering another
    // connection on top - the settings panel offers one input/one output.
    //
    // This has to go through the name-based jack_disconnect() API: our
    // settings client does not own AmpForge's ports, and JACK refuses
    // jack_port_disconnect() for a port the calling client doesn't own.
    const char** const connections = api().port_get_all_connections(b.client, port);
    if (connections != nullptr)
    {
        for (int i = 0; connections[i] != nullptr; ++i)
        {
            if (input)
                api().disconnect_(b.client, connections[i], own.c_str());
            else
                api().disconnect_(b.client, own.c_str(), connections[i]);
        }
        freePortList(connections);
    }

    bool ok = true;
    if (name != nullptr && name[0] != '\0')
    {
        ok = input
            ? api().connect_(b.client, name, own.c_str())
            : api().connect_(b.client, own.c_str(), name);
    }

    refreshLocked();
    return ok;
#else
    (void)input;
    (void)name;
    return false;
#endif
}

// PipeWire's JACK layer has no "set sample rate" API either, but its
// settings metadata does. Only attempted on Linux, and only after the JACK
// path above has failed/no-opped - a real jackd simply reports failure and
// the UI explains that the rate is fixed at server startup.
bool pipeWireMetadata(const char* key, int value)
{
#if defined(__linux__)
    char command[192];
    std::snprintf(command, sizeof(command),
                  "pw-metadata -n settings 0 %s %d >/dev/null 2>&1", key, value);
    return std::system(command) == 0;
#else
    (void)key;
    (void)value;
    return false;
#endif
}

} // namespace

extern "C" {

bool ampforgeStandaloneAudioAvailable()
{
    // Opening a real JACK client is the only reliable way to tell "JACK /
    // PipeWire is actually running" apart from "libjack merely installed";
    // it's cached, so this happens at most once per process.
    return ensureOpen();
}

bool ampforgeStandaloneApp()
{
    // This translation unit is only linked into the jack/standalone
    // executable, so reaching it at all already proves we're the standalone
    // app. Always true, even on macOS where the audio bridge above is
    // Linux-only - the updater is platform-independent.
    return true;
}

int ampforgeStandaloneAudioGetBufferSize()
{
    if (!ensureOpen())
        return 0;
#if defined(__linux__)
    return static_cast<int>(api().get_buffer_size(bridge().client));
#else
    return 0;
#endif
}

int ampforgeStandaloneAudioGetSampleRate()
{
    if (!ensureOpen())
        return 0;
#if defined(__linux__)
    return static_cast<int>(api().get_sample_rate(bridge().client));
#else
    return 0;
#endif
}

bool ampforgeStandaloneAudioSetBufferSize(int frames)
{
    if (frames <= 0 || !ensureOpen())
        return false;

#if defined(__linux__)
    if (api().set_buffer_size(bridge().client, static_cast<jack_nframes_t>(frames)) == 0)
        return true;
#endif

    // PipeWire sometimes refuses the JACK call but accepts its own quantum
    // setting; this is exactly what the reporter of the "no latency settings"
    // feedback had to type by hand.
    return pipeWireMetadata("clock.force-quantum", frames);
}

bool ampforgeStandaloneAudioSetSampleRate(int rate)
{
    if (rate <= 0 || !ampforgeStandaloneAudioAvailable())
        return false;

    return pipeWireMetadata("clock.force-rate", rate);
}

int ampforgeStandaloneAudioGetInputPortCount()
{
    if (!ensureOpen())
        return 0;
    return static_cast<int>(bridge().inputs.size());
}

const char* ampforgeStandaloneAudioGetInputPortName(int index)
{
    const AudioBridge& b = bridge();
    if (index < 0 || static_cast<size_t>(index) >= b.inputs.size())
        return nullptr;
    return b.inputs[static_cast<size_t>(index)].c_str();
}

const char* ampforgeStandaloneAudioGetInputPort()
{
    if (!ensureOpen())
        return "";
    return bridge().input.c_str();
}

bool ampforgeStandaloneAudioSetInputPort(const char* name)
{
    return setPort(true, name);
}

int ampforgeStandaloneAudioGetOutputPortCount()
{
    if (!ensureOpen())
        return 0;
    return static_cast<int>(bridge().outputs.size());
}

const char* ampforgeStandaloneAudioGetOutputPortName(int index)
{
    const AudioBridge& b = bridge();
    if (index < 0 || static_cast<size_t>(index) >= b.outputs.size())
        return nullptr;
    return b.outputs[static_cast<size_t>(index)].c_str();
}

const char* ampforgeStandaloneAudioGetOutputPort()
{
    if (!ensureOpen())
        return "";
    return bridge().output.c_str();
}

bool ampforgeStandaloneAudioSetOutputPort(const char* name)
{
    return setPort(false, name);
}

const char* ampforgeStandaloneAudioGetOutputName()
{
#if defined(__APPLE__)
    return openedDevices().outputName.c_str();
#else
    if (!ensureOpen())
        return "";
    refreshLocked();
    return bridge().output.c_str();
#endif
}

const char* ampforgeStandaloneAudioGetInputName()
{
#if defined(__APPLE__)
    return openedDevices().inputName.c_str();
#else
    return "";
#endif
}

void ampforgeStandaloneAudioReopened()
{
#if defined(__APPLE__)
    openedDevices() = OpenedDevices();
#endif
}

void ampforgeStandaloneAudioRefresh()
{
    refreshLocked();
}

} // extern "C"
