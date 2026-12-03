/*
 * AmpForge - update checker implementation.
 *
 * See UpdateChecker.hpp for the high-level design. This file only uses
 * plain C++17 plus the OS's own process APIs; the actual HTTP transfer and
 * archive extraction are done by curl/wget/tar through the shell, which
 * keeps the plugin/UI build free of a third-party networking dependency.
 */

#include "UpdateChecker.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
# include <windows.h>
# define AMPFORGE_POPEN _popen
# define AMPFORGE_PCLOSE _pclose
#elif defined(__APPLE__)
# include <climits>
# include <mach-o/dyld.h>
# include <sys/wait.h>
# include <unistd.h>
# define AMPFORGE_POPEN popen
# define AMPFORGE_PCLOSE pclose
#else
# include <limits.h>
# include <sys/wait.h>
# include <unistd.h>
# define AMPFORGE_POPEN popen
# define AMPFORGE_PCLOSE pclose
#endif

namespace {

constexpr const char* kRepo = "Loursy/AmpForge";
constexpr const char* kReleasesUrlPrefix = "https://github.com/Loursy/AmpForge/releases";
constexpr const char* kAssetUrlPrefix = "https://github.com/Loursy/AmpForge/releases/download/";
constexpr const char* kApiUrl = "https://api.github.com/repos/Loursy/AmpForge/releases/latest";

// ---------------------------------------------------------------- helpers

#if !defined(_WIN32)
std::string shellQuote(const std::string& value)
{
    std::string out;
    out.reserve(value.size() + 2);
    out += '\'';
    for (char c : value)
    {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    out += '\'';
    return out;
}
#endif

bool runCommandCapture(const std::string& command, std::string& output)
{
    output.clear();

#if defined(_WIN32)
    FILE* pipe = _popen(command.c_str(), "rb");
#else
    FILE* pipe = popen(command.c_str(), "r");
#endif
    if (pipe == nullptr)
        return false;

    char buffer[4096];
    while (true)
    {
        const std::size_t read = std::fread(buffer, 1, sizeof(buffer), pipe);
        if (read > 0)
        {
            output.append(buffer, read);
            // Release notes can be long, but the fields we actually parse
            // live near the top; capping keeps a hostile/huge response from
            // ballooning memory.
            if (output.size() > 8 * 1024 * 1024)
                break;
        }

        if (read < sizeof(buffer))
        {
            if (std::feof(pipe) != 0 || std::ferror(pipe) != 0)
                break;
        }
    }

    const int status = AMPFORGE_PCLOSE(pipe);
#if defined(_WIN32)
    return status == 0;
#else
    return status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

// Fetches a small text document over HTTPS. GitHub's API requires a
// User-Agent; curl always sends one, but setting it explicitly keeps the
// request valid even if that ever changes.
bool httpGet(const std::string& url, std::string& output)
{
#if defined(_WIN32)
    const std::string redirect = "2>NUL";
    const std::string quoted = "\"" + url + "\"";
#else
    const std::string redirect = "2>/dev/null";
    const std::string quoted = shellQuote(url);
#endif

    std::string command =
        "curl -fsSL --max-time 12 "
        "-H \"User-Agent: AmpForge/" + std::string(AMPFORGE_VERSION) + "\" "
        "-H \"Accept: application/vnd.github+json\" " +
        quoted + " " + redirect;

    if (runCommandCapture(command, output) && !output.empty())
        return true;

    // wget is a common minimal-install fallback on Linux.
    output.clear();
#if defined(_WIN32)
    command = "wget -q -O - --timeout=12 " + quoted + " " + redirect;
#else
    command = "wget -q -O - --timeout=12 " + quoted + " " + redirect;
#endif
    return runCommandCapture(command, output) && !output.empty();
}

// Parses a JSON string literal starting at `quotePos` (which must point at
// the opening quote). Handles the escapes that can appear in GitHub's
// fields; \uXXXX is decoded for ASCII (all version/URLs/digests are ASCII).
bool parseJsonStringAt(const std::string& json, std::size_t quotePos,
                       std::string& out, std::size_t* endPos)
{
    if (quotePos >= json.size() || json[quotePos] != '"')
        return false;

    out.clear();
    for (std::size_t i = quotePos + 1; i < json.size(); ++i)
    {
        const char c = json[i];
        if (c == '"')
        {
            if (endPos != nullptr)
                *endPos = i + 1;
            return true;
        }

        if (c != '\\')
        {
            out += c;
            continue;
        }

        if (++i >= json.size())
            return false;

        switch (json[i])
        {
        case '"':  out += '"';  break;
        case '\\': out += '\\'; break;
        case '/':  out += '/';  break;
        case 'b':  out += '\b'; break;
        case 'f':  out += '\f'; break;
        case 'n':  out += '\n'; break;
        case 'r':  out += '\r'; break;
        case 't':  out += '\t'; break;
        case 'u':
        {
            if (i + 4 >= json.size())
                return false;
            unsigned int cp = 0;
            for (int k = 0; k < 4; ++k)
            {
                const char h = json[++i];
                cp <<= 4;
                if (h >= '0' && h <= '9')      cp |= static_cast<unsigned int>(h - '0');
                else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned int>(h - 'a' + 10);
                else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned int>(h - 'A' + 10);
                else return false;
            }
            out += (cp < 0x80) ? static_cast<char>(cp) : '?';
            break;
        }
        default:
            out += json[i];
            break;
        }
    }

    return false;
}

bool findJsonString(const std::string& json, const std::string& key,
                    std::string& out, std::size_t searchFrom = 0)
{
    const std::string needle = "\"" + key + "\"";
    std::size_t pos = json.find(needle, searchFrom);
    if (pos == std::string::npos)
        return false;

    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos)
        return false;

    pos = json.find_first_not_of(" \t\r\n", pos + 1);
    if (pos == std::string::npos || json[pos] != '"')
        return false;

    return parseJsonStringAt(json, pos, out, nullptr);
}

// Finds one asset object by its `name` and extracts its download URL plus
// GitHub's optional "digest" field. Only searches inside the assets array so
// a matching word in the release notes can't be mistaken for an asset.
bool findAsset(const std::string& json, const std::string& assetName,
               std::string& url, std::string& digest)
{
    url.clear();
    digest.clear();

    std::size_t search = json.find("\"assets\"");
    if (search == std::string::npos)
        return false;

    while (true)
    {
        const std::size_t namePos = json.find("\"name\"", search);
        if (namePos == std::string::npos)
            return false;

        const std::size_t colon = json.find(':', namePos + 6);
        if (colon == std::string::npos)
            return false;

        const std::size_t quotePos = json.find_first_not_of(" \t\r\n", colon + 1);
        if (quotePos == std::string::npos || json[quotePos] != '"')
            return false;

        std::string value;
        std::size_t valueEnd = 0;
        if (!parseJsonStringAt(json, quotePos, value, &valueEnd))
            return false;

        if (value == assetName)
        {
            // Asset objects are flat; the next top-level "name" starts the
            // next asset. Searching only this slice also keeps the release
            // title's own "name" from being considered.
            const std::size_t next = json.find("\"name\"", valueEnd);
            const std::size_t end = (next == std::string::npos) ? json.size() : next;
            const std::string slice = json.substr(valueEnd, end - valueEnd);
            findJsonString(slice, "browser_download_url", url);
            findJsonString(slice, "digest", digest);
            return true;
        }

        search = valueEnd;
    }
}

std::string normalizeDigest(std::string digest)
{
    if (digest.rfind("sha256:", 0) == 0)
        digest.erase(0, 7);

    std::transform(digest.begin(), digest.end(), digest.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (digest.size() != 64 || digest.find_first_not_of("0123456789abcdef") != std::string::npos)
        return std::string();

    return digest;
}

std::string extractSha256(const std::string& text)
{
    std::string run;
    for (char c : text)
    {
        if (std::isxdigit(static_cast<unsigned char>(c)) != 0)
        {
            run += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (run.size() == 64)
                return run;
        }
        else
        {
            run.clear();
        }
    }
    return std::string();
}

bool parseVersionParts(const std::string& version, int parts[3])
{
    std::string value = version;
    if (!value.empty() && (value[0] == 'v' || value[0] == 'V'))
        value.erase(0, 1);

    const std::size_t suffix = value.find_first_of("-+");
    if (suffix != std::string::npos)
        value.erase(suffix);

    parts[0] = parts[1] = parts[2] = 0;
    return std::sscanf(value.c_str(), "%d.%d.%d",
                       &parts[0], &parts[1], &parts[2]) >= 1;
}

// Negative when a < b, 0 when equal, positive when a > b. Unparseable
// versions fall back to plain string inequality so we never claim a newer
// build is older.
int compareVersions(const std::string& a, const std::string& b)
{
    int pa[3] = {};
    int pb[3] = {};
    if (!parseVersionParts(a, pa) || !parseVersionParts(b, pb))
        return (a == b) ? 0 : -1;

    for (int i = 0; i < 3; ++i)
    {
        if (pa[i] != pb[i])
            return (pa[i] < pb[i]) ? -1 : 1;
    }
    return 0;
}

bool platformAutoInstallSupported()
{
#if defined(__linux__) && defined(__x86_64__)
    return true;
#else
    return false;
#endif
}

std::string assetNameForPlatform(const std::string& version)
{
#if defined(__linux__) && defined(__x86_64__)
    return "AmpForge-" + version + "-linux-x86_64.tar.gz";
#elif defined(__APPLE__)
    return "AmpForge-" + version + "-macos.zip";
#else
    (void)version;
    return std::string();
#endif
}

bool isTrustedAssetUrl(const std::string& url)
{
    return url.rfind(kAssetUrlPrefix, 0) == 0;
}

bool isTrustedReleaseUrl(const std::string& url)
{
    return url.rfind(kReleasesUrlPrefix, 0) == 0;
}

AmpForgeUpdate::UpdateInfo fetchLatest(const std::string& currentVersion)
{
    using AmpForgeUpdate::CheckStatus;
    using AmpForgeUpdate::UpdateInfo;

    UpdateInfo info;
    info.currentVersion = currentVersion;
    info.autoInstallSupported = platformAutoInstallSupported();

    std::string json;
    if (!httpGet(kApiUrl, json))
    {
        info.status = CheckStatus::Error;
        info.message = "Could not reach GitHub. Check your connection, or open the release page manually.";
        return info;
    }

    std::string tag;
    if (!findJsonString(json, "tag_name", tag) || tag.empty())
    {
        info.status = CheckStatus::Error;
        info.message = "GitHub returned an unexpected response.";
        return info;
    }

    if (tag[0] == 'v' || tag[0] == 'V')
        tag.erase(0, 1);

    info.latestVersion = tag;

    std::string releaseUrl;
    if (!findJsonString(json, "html_url", releaseUrl) || !isTrustedReleaseUrl(releaseUrl))
        releaseUrl = std::string(kReleasesUrlPrefix) + "/tag/v" + tag;
    info.releaseUrl = releaseUrl;

    if (compareVersions(tag, currentVersion) <= 0)
    {
        info.status = CheckStatus::UpToDate;
        info.message = "You're running the latest version.";
        return info;
    }

    info.status = CheckStatus::Available;
    info.message = "A newer version is available.";

    const std::string assetName = assetNameForPlatform(tag);
    if (!assetName.empty())
    {
        std::string url;
        std::string digest;
        if (findAsset(json, assetName, url, digest) && isTrustedAssetUrl(url))
        {
            info.assetName = assetName;
            info.assetUrl = url;
            info.assetDigest = normalizeDigest(digest);
        }

        // Older GitHub API responses (and some mirrors) don't include the
        // asset "digest" field. CI also publishes <asset>.sha256, so fall
        // back to that before giving up on automatic installation.
        if (!info.assetUrl.empty() && info.assetDigest.empty())
        {
            std::string checksumText;
            if (httpGet(info.assetUrl + ".sha256", checksumText))
                info.assetDigest = extractSha256(checksumText);
        }
    }

    return info;
}

#if defined(__linux__) && defined(__x86_64__)

std::string currentExecutablePath()
{
    char buffer[4096];
    const ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (length <= 0)
        return std::string();

    buffer[length] = '\0';
    return std::string(buffer);
}

int runCommandStatus(const std::string& command)
{
    const int status = std::system(command.c_str());
    if (status == -1)
        return -1;
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

AmpForgeUpdate::InstallResult performInstall(const AmpForgeUpdate::UpdateInfo& info)
{
    using AmpForgeUpdate::InstallStatus;
    using AmpForgeUpdate::InstallResult;

    InstallResult result;

    const std::string executable = currentExecutablePath();
    if (executable.empty())
    {
        result.status = InstallStatus::Error;
        result.message = "Could not locate the running AmpForge executable.";
        return result;
    }

    std::filesystem::path scriptPath;
    try
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        scriptPath = std::filesystem::temp_directory_path() /
                     ("ampforge-update-" + std::to_string(stamp) + ".sh");
    }
    catch (const std::exception&)
    {
        result.status = InstallStatus::Error;
        result.message = "Could not create a temporary update script.";
        return result;
    }

    {
        std::ofstream script(scriptPath, std::ios::binary | std::ios::trunc);
        if (!script)
        {
            result.status = InstallStatus::Error;
            result.message = "Could not create a temporary update script.";
            return result;
        }

        // The release asset, digest and executable path are all either
        // validated GitHub URLs or the resolved /proc/self/exe path; they
        // are still single-quoted so spaces/special characters can't break
        // the script. Download and extraction stay out of this process so a
        // slow connection never blocks the UI.
        script
            << "#!/bin/sh\n"
            << "set -eu\n"
            << "tmp=\"$(mktemp -d)\"\n"
            << "trap 'rm -rf \"$tmp\"' EXIT\n"
            << "url=" << shellQuote(info.assetUrl) << "\n"
            << "expected=" << shellQuote(info.assetDigest) << "\n"
            << "exe=" << shellQuote(executable) << "\n"
            << "dest=\"$tmp/update.tar.gz\"\n"
            << "if command -v curl >/dev/null 2>&1; then\n"
            << "  curl -fsSL --max-time 120 -o \"$dest\" \"$url\"\n"
            << "elif command -v wget >/dev/null 2>&1; then\n"
            << "  wget -q -O \"$dest\" \"$url\"\n"
            << "else\n"
            << "  echo 'Neither curl nor wget is available.' >&2\n"
            << "  exit 10\n"
            << "fi\n"
            << "actual=\"$(sha256sum \"$dest\" | awk '{print $1}')\"\n"
            << "if [ \"$actual\" != \"$expected\" ]; then\n"
            << "  echo 'Checksum mismatch.' >&2\n"
            << "  exit 11\n"
            << "fi\n"
            << "tar -xzf \"$dest\" -C \"$tmp\"\n"
            << "src=\"$(find \"$tmp\" -type f -path '*/bin/ampforge_main' | head -n 1)\"\n"
            << "if [ -z \"$src\" ]; then\n"
            << "  echo 'ampforge_main not found in the archive.' >&2\n"
            << "  exit 12\n"
            << "fi\n"
            << "chmod +x \"$src\"\n"
            << "new_exe=\"${exe}.new.$$\"\n"
            << "cp \"$src\" \"$new_exe\"\n"
            << "chmod +x \"$new_exe\"\n"
            << "mv -f \"$new_exe\" \"$exe\"\n";
    }

    const int code = runCommandStatus("sh " + shellQuote(scriptPath.string()));

    std::error_code ignored;
    std::filesystem::remove(scriptPath, ignored);

    if (code == 0)
    {
        result.status = InstallStatus::Done;
        result.message = "Update installed. Restart AmpForge to finish.";
    }
    else
    {
        result.status = InstallStatus::Error;
        result.message = "Update failed (code " + std::to_string(code) +
                         "). You can download it manually from the release page.";
    }

    return result;
}

#else

AmpForgeUpdate::InstallResult performInstall(const AmpForgeUpdate::UpdateInfo&)
{
    AmpForgeUpdate::InstallResult result;
    result.status = AmpForgeUpdate::InstallStatus::Error;
    result.message = "Automatic installation isn't supported on this platform - use the release page.";
    return result;
}

#endif

} // namespace

namespace AmpForgeUpdate {

struct Checker::Impl
{
    mutable std::mutex mutex;
    UpdateInfo info;
    InstallResult install;
    std::uint64_t revision = 0;
    std::uint64_t installRevision = 0;
    bool checkRunning = false;
    bool installRunning = false;
};

Checker::Checker()
    : impl(std::make_shared<Impl>())
{
}

Checker::~Checker() = default;

void Checker::check(const std::string& currentVersion)
{
    const std::shared_ptr<Impl> state = impl;

    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->checkRunning)
            return;

        state->checkRunning = true;
        state->info = UpdateInfo();
        state->info.status = CheckStatus::Checking;
        state->info.currentVersion = currentVersion;
        state->info.autoInstallSupported = platformAutoInstallSupported();
        state->info.revision = ++state->revision;
    }

    std::thread([state, currentVersion]() {
        UpdateInfo result = fetchLatest(currentVersion);

        std::lock_guard<std::mutex> lock(state->mutex);
        state->checkRunning = false;
        result.revision = ++state->revision;
        state->info = result;
    }).detach();
}

UpdateInfo Checker::info() const
{
    std::lock_guard<std::mutex> lock(impl->mutex);
    return impl->info;
}

InstallResult Checker::lastInstall() const
{
    std::lock_guard<std::mutex> lock(impl->mutex);
    return impl->install;
}

bool Checker::canAutoInstall(const UpdateInfo& info) const
{
#if defined(__linux__) && defined(__x86_64__)
    return info.status == CheckStatus::Available &&
           info.autoInstallSupported &&
           isTrustedAssetUrl(info.assetUrl) &&
           !info.assetDigest.empty();
#else
    (void)info;
    return false;
#endif
}

bool Checker::startInstall(const UpdateInfo& info)
{
    if (!canAutoInstall(info))
        return false;

    const std::shared_ptr<Impl> state = impl;

    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->installRunning)
            return false;

        state->installRunning = true;
        state->install.status = InstallStatus::Running;
        state->install.message = "Downloading and installing version " + info.latestVersion + "...";
        state->install.revision = ++state->installRevision;
    }

    std::thread([state, info]() {
        InstallResult result = performInstall(info);

        std::lock_guard<std::mutex> lock(state->mutex);
        state->installRunning = false;
        result.revision = ++state->installRevision;
        state->install = result;
    }).detach();

    return true;
}

std::string Checker::currentVersion()
{
    return AMPFORGE_VERSION;
}

void Checker::openReleasePage(const std::string& url)
{
    // Only ever hand a known AmpForge GitHub URL to the browser. A malformed
    // release response must not turn this into an arbitrary command.
    if (!isTrustedReleaseUrl(url))
        return;

#if defined(_WIN32)
    const std::string command = "start \"\" \"" + url + "\"";
#elif defined(__APPLE__)
    const std::string command = "open " + shellQuote(url) + " >/dev/null 2>&1 &";
#else
    const std::string quoted = shellQuote(url);
    const std::string command =
        "(xdg-open " + quoted + " || gio open " + quoted +
        " || sensible-browser " + quoted + ") >/dev/null 2>&1 &";
#endif
    std::system(command.c_str());
}

} // namespace AmpForgeUpdate
