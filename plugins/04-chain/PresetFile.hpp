#pragma once

/*
 * AmpForge - versioned preset file format.
 *
 * This is the persistence contract described in docs/COMPATIBILITY.md,
 * kept in a DPF-free header so the unit tests can exercise it without
 * building a plugin. ChainUI.cpp uses it for user_presets.txt,
 * factory_overrides.txt and exported .ampforgepreset files.
 *
 * Grammar:
 *
 *   AMPFORGE-PRESETS <version>   (optional; absent = legacy version 1)
 *   PRESET
 *   <name>
 *   <value>                      (one per parameter, in parameter order)
 *   ...
 *   ENDPRESET
 *
 * Compatibility rules, in one place:
 *
 *  * Parameter values are append-only. New parameters are always added at
 *    the end of the parameter list, never inserted or renumbered. Parsing
 *    reads until ENDPRESET, so an older file (fewer values) leaves the new
 *    trailing slots at the caller's defaults, and a newer file (more
 *    values) is still readable by an older build, which ignores the extras.
 *  * The grammar itself only changes with a version bump. A file whose
 *    header names a newer version than this build understands is reported
 *    as NewerFormat and NOT parsed, so the caller can leave it untouched
 *    instead of reinterpreting (and later overwriting) it with an older
 *    grammar.
 *  * Version 1 is the implicit header-less format every build before 0.6
 *    wrote. Version 2 adds the header but keeps the exact same
 *    PRESET/ENDPRESET grammar, so either side can read the other.
 */

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <istream>
#include <ostream>
#include <string>
#include <vector>

namespace AmpForgePresetFile {

constexpr int kFormatVersion = 2;
constexpr const char* kHeader = "AMPFORGE-PRESETS";

// One preset. N is the caller's parameter count; keeping it a template
// argument means this header doesn't have to know about kParamCount (and
// therefore can be tested with a small, readable N).
template <uint32_t N>
struct Entry
{
    std::string name;
    float values[N];
};

enum class ParseResult
{
    Ok,
    // The file says it was written by a newer, incompatible format. `out`
    // is empty and the caller must not save over that file.
    NewerFormat
};

// Reads one line and removes a trailing '\r'. std::ifstream's text mode
// translates CRLF to LF on Windows, but a Windows-exported preset imported
// on Linux/macOS arrives with bare CRs. Without this, names keep a stray
// '\r' and the "ENDPRESET\r" sentinel never matches, silently discarding
// everything after the first preset.
inline bool readLine(std::istream& f, std::string& line)
{
    if (!std::getline(f, line))
        return false;
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    return true;
}

// Returns the version named by a header line, 0 for a line that isn't a
// header at all, or -1 for a malformed header.
inline int headerVersion(const std::string& line)
{
    if (line.rfind(kHeader, 0) != 0)
        return 0;

    const std::size_t space = line.find(' ');
    if (space == std::string::npos)
        return -1;

    const char* text = line.c_str() + space + 1;
    char* end = nullptr;
    const long version = std::strtol(text, &end, 10);
    if (end == text || version <= 0 || version > 100000)
        return -1;

    return static_cast<int>(version);
}

// Parses one value line. Returns false for blank/garbled/non-finite input
// so the caller can fall back to its default instead of writing a zero (or
// a NaN that would later poison drawing math) over a parameter the file
// never really carried.
inline bool parseValue(const std::string& line, float& value)
{
    const char* text = line.c_str();
    char* end = nullptr;
    const float parsed = std::strtof(text, &end);
    if (end == text || !std::isfinite(parsed))
        return false;
    value = parsed;
    return true;
}

// Writes a value using the stable six-decimal format older releases used.
inline std::string formatValue(float value)
{
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.6f", value);
    return buffer;
}

// Parses every PRESET block in the stream into `out`, filling missing
// trailing values from `defaults`. `out` is cleared first.
template <uint32_t N>
ParseResult parse(std::istream& f, const float (&defaults)[N], std::vector<Entry<N>>& out)
{
    out.clear();

    std::string line;
    while (readLine(f, line))
    {
        // Optional format header. Legacy files have none (implicit version
        // 1) and simply fall through to the PRESET scan.
        if (line.rfind(kHeader, 0) == 0)
        {
            const int version = headerVersion(line);
            if (version < 0)
                continue; // malformed header line: ignore, keep scanning

            if (version > kFormatVersion)
            {
                out.clear();
                return ParseResult::NewerFormat;
            }
            continue;
        }

        if (line != "PRESET")
            continue;

        Entry<N> preset{};
        readLine(f, preset.name);

        uint32_t i = 0;
        bool foundEnd = false;
        while (readLine(f, line))
        {
            if (line == "ENDPRESET")
            {
                foundEnd = true;
                break;
            }
            if (i < N && !parseValue(line, preset.values[i]))
                preset.values[i] = defaults[i];
            ++i;
        }

        // Distinguishes "older file with fewer values, terminated properly"
        // (fine - fill the rest below) from "truncated mid-write, no
        // ENDPRESET before EOF" (discard, so a crash can't leave a bogus
        // default preset permanently in the list).
        if (foundEnd)
        {
            for (uint32_t j = i; j < N; ++j)
                preset.values[j] = defaults[j];
            out.push_back(preset);
        }
    }

    return ParseResult::Ok;
}

// Writes `presets` with the current header and grammar.
template <uint32_t N>
void write(std::ostream& f, const std::vector<Entry<N>>& presets)
{
    f << kHeader << " " << kFormatVersion << "\n";
    for (const Entry<N>& preset : presets)
    {
        f << "PRESET\n" << preset.name << "\n";
        for (uint32_t i = 0; i < N; ++i)
            f << formatValue(preset.values[i]) << "\n";
        f << "ENDPRESET\n";
    }
}

} // namespace AmpForgePresetFile
