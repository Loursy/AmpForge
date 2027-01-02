/*
 * AmpForge - TONE3000 integration.
 *
 * What this is: a one-tone-at-a-time download path for the two file-loader
 * slots AmpForge already has. The NAM card's "TONE3000" button opens
 * tone3000.com's own catalog in the user's browser (filtered to NAM models),
 * the user picks a tone there, and this module turns that pick into a .nam
 * file in the local library and a path the UI can hand straight to
 * NamBlock::loadModel(). The Cabinet card does the same with `format=ir` and
 * CabinetBlock::loadImpulseResponse().
 *
 * Why the browser and not an embedded webview: every platform AmpForge ships
 * on has a maintained browser with the user's TONE3000 session already in it.
 * An embedded webview would add WebView2/WebKitGTK as a runtime dependency,
 * break the "no new dependencies" rule the rest of this tree follows, and
 * make the plugin UI fragile in hosts that reparent or resize their windows.
 * TONE3000's own docs recommend the system browser for native apps, and their
 * `select` flow exists precisely so an integration doesn't have to build (or
 * scrape) a catalog UI of its own.
 *
 * How the pick gets back: OAuth 2.0 with PKCE (RFC 7636) and a loopback
 * redirect (RFC 8252 section 7.3). We bind a one-shot listener on
 * 127.0.0.1 with an ephemeral port, pass `http://localhost:<port>/` as
 * redirect_uri - publishable keys have loopback redirects auto-allowed, so
 * nothing needs registering - and wait for the browser to come back with
 * `?code=...&state=...&tone_id=...`. The authorization code is exchanged for
 * a bearer token, the tone's models are fetched, one is downloaded, and the
 * file lands in the library folder.
 *
 * Why curl instead of a TLS library: exactly the same reasoning as
 * UpdateChecker - curl ships with every OS we target, and the alternative is
 * vendoring OpenSSL/mbedTLS into every plugin binary. One difference
 * matters though: API requests carry an access token, so it must not appear
 * on the command line where `ps`/Task Manager can read it. Requests are
 * therefore described in a temporary curl config file (mode 0600 on POSIX)
 * and curl is invoked with just `--config <path>` plus non-sensitive flags.
 *
 * Tokens: stored next to the user presets (`<config>/tone3000.json`,
 * chmod 0600 on POSIX). This is not the OS keychain - doing that properly
 * needs a platform API per OS - but it is a per-user file with restrictive
 * permissions, and the file only ever holds TONE3000's own OAuth tokens.
 *
 * Abuse rules this module is built to respect (TONE3000's API terms):
 *   - nothing is fetched in the background; every request starts from a
 *     click, and the whole flow is one tone the user picked;
 *   - no bulk downloading, no preloading, no catalog scraping - the catalog
 *     is TONE3000's own page, and we never enumerate it ourselves;
 *   - downloaded files stay on this machine, in the user's own library.
 *
 * Everything is asynchronous. begin() returns immediately; a worker thread
 * owns the flow and only ever writes to a mutex-protected Snapshot. The UI
 * polls snapshot() from uiIdle() and repaints when `revision` changes, the
 * same pattern UpdateChecker uses.
 *
 * API surface used (TONE3000 API v1):
 *   GET  /api/v1/oauth/authorize?prompt=select_tone&format=nam|ir&...
 *   POST /api/v1/oauth/token          (authorization_code + refresh_token)
 *   GET  /api/v1/user
 *   GET  /api/v1/tones/{id}
 *   GET  /api/v1/models?tone_id={id}
 *   GET  model_url                    (Bearer, same origin only)
 */

#ifndef AMPFORGE_TONE3000_HPP_INCLUDED
#define AMPFORGE_TONE3000_HPP_INCLUDED

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace AmpForgeTone3000 {

// Which of the two file-loader slots the user is filling. It decides the
// catalog filter (`format=nam` vs `format=ir`), the library subfolder, and
// which file extension the downloaded file must have.
enum class AssetKind
{
    Nam,
    Ir
};

enum class Phase
{
    Idle,             // nothing running; the dialog shows its intro
    Starting,         // binding the loopback port, building the PKCE pair
    WaitingForBrowser,// browser is open, waiting for the redirect
    LoadingTone,      // exchanging the code, fetching tone + models
    ChoosingModel,    // the tone has several models; waiting for the user
    Downloading,      // fetching the chosen model file
    Done,             // file is in the library and ready to load
    Error             // see Snapshot::error
};

// Everything the dialog needs to say about a failure. Kept as an enum (not
// just a string) so the UI can decide whether "Try again" makes sense, and
// so the copy for each case lives in one place rather than being assembled
// from HTTP status codes in the middle of drawing code.
enum class ErrorKind
{
    None,
    NotConfigured, // build has no publishable client id
    Listener,      // could not bind 127.0.0.1
    Browser,       // could not hand the URL to the OS
    Timeout,       // browser never came back
    Callback,      // redirect carried an error, or state didn't match
    Auth,          // token exchange / refresh rejected
    Network,       // transport failure (no connection, curl missing, ...)
    Response,      // HTTP error or unparseable body
    Download,      // the model file itself failed to download
    InvalidFile,   // downloaded bytes don't look like a .nam / .wav
    Disk,          // could not write into the library
    Cancelled      // the user cancelled; shown as a neutral note
};

// One downloadable model row of a tone. TONE3000 calls these "models"; a
// single tone often has several (different mics, positions, or NAM
// architectures), which is why the dialog shows a picker instead of
// silently choosing one.
struct ModelEntry
{
    int id = 0;
    std::string name;
    // Direct download URL. Only ever requested with the bearer token when it
    // points at the TONE3000 API origin - see isSameOrigin() in the .cpp for
    // why a URL from the payload must not get the token blindly.
    std::string url;
    // Display-only labels, "" when the payload didn't carry them.
    std::string architecture; // "A1", "A2", "Custom", ...
    std::string size;         // "Standard", "Lite", "Feather", ...
    long long bytes = 0;      // 0 when unknown
};

// The tone the user picked, plus its models. Everything here is shown in the
// dialog and copied into the sidecar file next to the download, so the
// library can show where a file came from long after the session is gone.
struct ToneDetails
{
    int id = 0;
    std::string title;
    std::string creator;   // "@handle" or display name, "" if unknown
    std::string gear;      // "amp", "amp-cab", "cab", "pedal", ...
    std::string format;    // "nam" / "ir"
    std::string pageUrl;   // human-facing tone page, for "Open on TONE3000"
    std::string description;
    std::vector<ModelEntry> models;
};

// The worker's whole observable state. Copied out under the mutex, so the
// UI never touches a half-updated flow.
struct Snapshot
{
    Phase phase = Phase::Idle;
    AssetKind kind = AssetKind::Nam;
    ErrorKind errorKind = ErrorKind::None;
    ToneDetails tone;
    // One line describing what is happening right now ("Waiting for your
    // pick in the browser..."), and the failure text when phase == Error.
    std::string status;
    std::string error;
    // Set once the file is safely in the library. The UI pushes this into
    // kNamModelStateKey / kCabinetIRStateKey exactly once per revision.
    std::string savedPath;
    // Bytes written so far for the file being downloaded (0 when idle).
    // Updated by a small watcher thread while curl runs, so a multi-megabyte
    // model still shows movement.
    long long downloadedBytes = 0;
    // Index into tone.models that is being (or was) downloaded.
    int chosenModel = -1;
    // The authorize URL the browser was handed. Non-empty from
    // WaitingForBrowser until the flow ends, so the dialog can offer "open
    // the page again" without rebuilding (and re-randomising) the PKCE pair.
    std::string authorizeUrl;
    // Cached session state, so the dialog can greet the user without a
    // network round trip.
    bool signedIn = false;
    std::string account;      // "@handle", "" when unknown
    bool onboarded = false;   // has the user seen the first-run explainer
    // Bumped on every change; the UI compares it to its own copy.
    std::uint64_t revision = 0;
};

// One row of the local library, built by scanLibrary(). Fields beyond `path`
// are best-effort: sidecar files written by a previous download fill the
// TONE3000 ones, and readNamInfo() fills the NAM-specific ones from the
// model file itself. Either can be missing for files the user dropped into
// the folder by hand, which is why the UI has to be happy with "Unknown".
struct LibraryEntry
{
    std::string path;
    AssetKind kind = AssetKind::Nam;
    long long bytes = 0;
    std::string addedAt;      // "YYYY-MM-DD", "" when unknown
    std::string title;        // tone title (sidecar) or file stem
    std::string creator;
    std::string gear;
    std::string pageUrl;
    std::string modelName;
    std::string architecture; // from the sidecar or the .nam header
    std::string size;         // "Standard"/"Lite"/... when the API said so
    // From the .nam header itself (empty for IRs and for files that don't
    // parse) - this is the part that lets the dialog actually *show* a NAM
    // file rather than just its name.
    std::string namName;
    std::string namModeledBy;
    std::string namGear;
    std::string namToneType;
    int sampleRate = 0;
    // True for .nam files found in the user's own folders (Desktop, Documents,
    // Downloads, Music and their OneDrive counterparts) rather than in the
    // TONE3000 library folder. Purely a display/source label - loading works
    // the same either way - but it lets the details pane tell "downloaded by
    // AmpForge" apart from "already on this PC", which is the question a user
    // asks when they open the Library looking for an old NAM and don't see it
    // in the TONE3000 folder.
    bool local = false;
};

class Client
{
public:
    Client();
    ~Client();

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // Starts the whole flow for one slot. No-op when a flow is already
    // running (the dialog protects its buttons, this is just belt and
    // braces against a double click). Never blocks.
    void begin(AssetKind kind);

    // Stops at the next safe point: closes the loopback listener, drops a
    // pending model choice, and lets a running curl finish (its own
    // --max-time bounds that). Safe to call from the UI thread.
    void cancel();

    // Called from the model picker. `index` indexes Snapshot::tone.models.
    // Ignored when the flow isn't waiting for a choice.
    void chooseModel(int index);

    // Hands the running flow's authorize URL to the browser again - the
    // "Open the page again" button, for when the tab was closed or the
    // browser never came to the front.
    void reopenBrowser();

    // Forgets the stored tokens (the dialog's "Sign out").
    void signOut();

    // True while a flow is running; the card buttons use it to show a
    // spinner-ish state instead of starting a second flow.
    bool busy() const;

    Snapshot snapshot() const;

    // Reads the token file and updates signedIn/account/onboarded in the
    // snapshot without any network traffic - called when the dialog opens so
    // it can greet a returning user instantly.
    void loadStoredSession();

    // Marks the first-run explainer as seen. Persisted with the tokens.
    void markOnboarded();

    // Opens a URL in the user's browser. Only http/https URLs are accepted,
    // so a malformed API payload can't turn this into an arbitrary command
    // launch (same rule UpdateChecker::openReleasePage applies).
    static void openUrl(const std::string& url);

    // Reveals a library folder in the OS file manager.
    static void openLibraryFolder(AssetKind kind);

    // Reveals an arbitrary folder (used for the Library's "Open folder" when
    // the selected row is a local .nam outside the TONE3000 download folders).
    static void openFolderPath(const std::string& dir);

    // The system's "choose a folder" dialog (DPF's own browser only picks
    // files). Blocks until it closes, so never call it from the UI thread.
    // Returns an empty string when cancelled.
    static bool canPickFolder();
    static std::string pickFolder();

    // Adds a folder, subfolders included, to the ones the Library scans.
    static void addLibraryFolder(const std::string& dir);

    // Full path of the folder downloads go into, created on first use.
    static std::string libraryDir(AssetKind kind);

    // Every loadable file the Library should list, newest first: the two
    // TONE3000 download folders plus .nam files already on this PC in the
    // usual user folders (Desktop/Documents/Downloads/Music and OneDrive
    // variants). Reads sidecars and .nam headers, and caches the home-folder
    // walk for ~15 s so the Library's periodic refresh stays cheap.
    static std::vector<LibraryEntry> scanLibrary();

    // Reads the display metadata out of a .nam file's own JSON header
    // without parsing (or copying) its weight arrays. False when the file
    // can't be opened or doesn't look like a .nam.
    static bool readNamInfo(const std::string& path, LibraryEntry& out);

    // True when this build was configured with a TONE3000 publishable key.
    static bool configured();

private:
    struct Impl;
    std::shared_ptr<Impl> impl;
};

} // namespace AmpForgeTone3000

#endif // AMPFORGE_TONE3000_HPP_INCLUDED
