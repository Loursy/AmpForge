/*
 * AmpForge - update checker.
 *
 * Standalone-only: the UI constructs one of these when
 * ampforgeStandaloneApp() says we're the standalone executable, then checks
 * GitHub Releases once at startup (and again on demand from the Updates
 * dialog). Plugin builds never start a check - a DAW plugin must not reach
 * out to the network on its own, and hosts may sandbox it anyway.
 *
 * The network side deliberately shells out to curl/wget instead of pulling a
 * TLS/HTTP library into the plugin build: the only request is one fixed
 * GitHub API URL, and curl is shipped by every Linux distro, macOS and
 * Windows 10+ we target. If it's missing, the check reports an error and the
 * dialog still offers the release page.
 *
 * Everything here is asynchronous: check()/startInstall() return immediately
 * and the worker only touches a shared state block, never UI objects. The UI
 * polls info()/lastInstall() from uiIdle() and repaints when `revision`
 * changes.
 */

#ifndef AMPFORGE_UPDATE_CHECKER_HPP_INCLUDED
#define AMPFORGE_UPDATE_CHECKER_HPP_INCLUDED

#include <cstdint>
#include <memory>
#include <string>

#ifndef AMPFORGE_VERSION
# define AMPFORGE_VERSION "0.0.0"
#endif

namespace AmpForgeUpdate {

enum class CheckStatus
{
    NotStarted,
    Checking,
    UpToDate,
    Available,
    Error
};

enum class InstallStatus
{
    Idle,
    Running,
    Done,
    Error
};

struct UpdateInfo
{
    CheckStatus status = CheckStatus::NotStarted;
    std::string currentVersion;
    std::string latestVersion;
    std::string releaseUrl;
    std::string assetName;
    std::string assetUrl;
    // Lower-case hex SHA-256, or empty when the release doesn't publish one.
    std::string assetDigest;
    bool autoInstallSupported = false;
    std::string message;
    // Bumped on every state change; the UI compares this to its own copy to
    // know when a repaint is needed.
    std::uint64_t revision = 0;
};

struct InstallResult
{
    InstallStatus status = InstallStatus::Idle;
    std::string message;
    std::uint64_t revision = 0;
};

class Checker
{
public:
    Checker();
    ~Checker();

    Checker(const Checker&) = delete;
    Checker& operator=(const Checker&) = delete;

    // Starts an asynchronous check. Calling it while a check is already
    // running is a no-op (the UI's "Check again" just waits for it).
    void check(const std::string& currentVersion);

    UpdateInfo info() const;
    InstallResult lastInstall() const;

    // True only where we can safely replace the running executable, i.e.
    // Linux x86_64 with a release asset that publishes a SHA-256 digest.
    bool canAutoInstall(const UpdateInfo& info) const;

    // Downloads, verifies and atomically replaces the standalone executable.
    // The running process keeps using the old inode until it is restarted.
    // Returns false if an install is already running or unsupported.
    bool startInstall(const UpdateInfo& info);

    static std::string currentVersion();

    // Opens a GitHub release page in the user's browser. URLs outside the
    // AmpForge repository are ignored, so a malformed release response can't
    // turn this into an arbitrary command launch.
    static void openReleasePage(const std::string& url);

private:
    struct Impl;
    std::shared_ptr<Impl> impl;
};

} // namespace AmpForgeUpdate

#endif // AMPFORGE_UPDATE_CHECKER_HPP_INCLUDED
