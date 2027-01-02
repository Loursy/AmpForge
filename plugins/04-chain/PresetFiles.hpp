#pragma once

/*
 * AmpForge - which NAM model and cabinet IR each preset was saved with.
 *
 * Kept in its own file (~/.config/ampforge/preset_files.txt) so the preset
 * format in PresetFile.hpp doesn't change. DPF-free, so it can be unit
 * tested.
 *
 *   AMPFORGE-PRESET-FILES 1
 *   PRESET
 *   <name>
 *   NAM <path>      (optional)
 *   IR <path>       (optional)
 *   ENDPRESET
 *
 * Paths under the home folder are stored as "~/...", so the file can be
 * copied to another machine. Unknown lines inside a block are ignored.
 */

#include "PresetFile.hpp"

#include <istream>
#include <map>
#include <ostream>
#include <string>

namespace AmpForgePresetFiles {

constexpr int kFormatVersion = 1;
constexpr const char* kHeader = "AMPFORGE-PRESET-FILES";

struct Files
{
    std::string nam;
    std::string ir;

    bool empty() const { return nam.empty() && ir.empty(); }
};

using FilesByPreset = std::map<std::string, Files>;

inline std::string shortenHome(const std::string& path, const std::string& home)
{
    if (!home.empty() && path.size() > home.size() && path.compare(0, home.size(), home) == 0 &&
        (path[home.size()] == '/' || path[home.size()] == '\\'))
        return "~" + path.substr(home.size());
    return path;
}

inline std::string expandHome(const std::string& path, const std::string& home)
{
    if (path.size() > 1 && path[0] == '~' && (path[1] == '/' || path[1] == '\\'))
        return home + path.substr(1);
    return path;
}

// Returns false if the file was written by a newer version; `out` is then
// empty and the caller must not overwrite the file.
inline bool parse(std::istream& f, const std::string& home, FilesByPreset& out)
{
    out.clear();

    std::string line;
    while (AmpForgePresetFile::readLine(f, line))
    {
        const std::string header = std::string(kHeader) + " ";
        if (line.rfind(header, 0) == 0)
        {
            if (std::atoi(line.c_str() + header.size()) > kFormatVersion)
                return false;
            continue;
        }

        if (line != "PRESET")
            continue;

        std::string name;
        AmpForgePresetFile::readLine(f, name);

        Files files;
        bool foundEnd = false;
        while (AmpForgePresetFile::readLine(f, line))
        {
            if (line == "ENDPRESET")
            {
                foundEnd = true;
                break;
            }
            if (line.rfind("NAM ", 0) == 0)
                files.nam = expandHome(line.substr(4), home);
            else if (line.rfind("IR ", 0) == 0)
                files.ir = expandHome(line.substr(3), home);
        }

        if (foundEnd && !name.empty() && !files.empty())
            out[name] = files;
    }

    return true;
}

inline void write(std::ostream& f, const std::string& home, const FilesByPreset& presets)
{
    f << kHeader << " " << kFormatVersion << "\n";
    for (const auto& preset : presets)
    {
        if (preset.second.empty())
            continue;
        f << "PRESET\n" << preset.first << "\n";
        if (!preset.second.nam.empty())
            f << "NAM " << shortenHome(preset.second.nam, home) << "\n";
        if (!preset.second.ir.empty())
            f << "IR " << shortenHome(preset.second.ir, home) << "\n";
        f << "ENDPRESET\n";
    }
}

} // namespace AmpForgePresetFiles
