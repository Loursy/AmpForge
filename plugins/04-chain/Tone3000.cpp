/*
 * AmpForge - TONE3000 integration implementation.
 *
 * See Tone3000.hpp for the design. This file is deliberately plain C++17:
 * sockets, curl and the filesystem are all the OS's own, so nothing here adds
 * a build dependency to any plugin format. The only non-obvious pieces are
 * the PKCE pair (SHA-256 + base64url), a small JSON reader, and a one-shot
 * loopback HTTP listener - each is written out rather than pulled in,
 * because pulling in a crypto/HTTP/JSON library for one feature would be a
 * far bigger change than the feature itself.
 */

#include "Tone3000.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
# ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
# endif
# include <winsock2.h>
# include <ws2tcpip.h>
# include <windows.h>
# include <shellapi.h>
# define AMPFORGE_POPEN _popen
# define AMPFORGE_PCLOSE _pclose
using SocketHandle = SOCKET;
static constexpr SocketHandle kInvalidSocketHandle = INVALID_SOCKET;
#else
# include <arpa/inet.h>
# include <netinet/in.h>
# include <sys/select.h>
# include <sys/socket.h>
# include <sys/stat.h>
# include <sys/wait.h>
# include <unistd.h>
# define AMPFORGE_POPEN popen
# define AMPFORGE_PCLOSE pclose
using SocketHandle = int;
static constexpr SocketHandle kInvalidSocketHandle = -1;
#endif

#ifndef AMPFORGE_VERSION
# define AMPFORGE_VERSION "0.0.0"
#endif

// The publishable key (OAuth client_id) this build ships with. It is a
// public identifier, not a secret - it is what TONE3000 shows on its
// authorize page and what every token request names. Never put the *secret*
// key (t3k_cs_...) in here: that one must never reach a user's machine.
//
// Release builds pass their own key with
// -DAMPFORGE_TONE3000_CLIENT_ID=... ; a plain source build falls back to the
// community key TONE3000 publishes in their MIT-licensed reference plugin
// for exactly this case (source builds and distro packages). Without any
// key the integration reports NotConfigured and does nothing else.
#ifndef AMPFORGE_TONE3000_CLIENT_ID
# define AMPFORGE_TONE3000_CLIENT_ID "t3k_pub_Ej7NYu-huVjA5TwLPTb_7xTblnD4ghQG"
#endif

namespace AmpForgeTone3000 {

namespace {

constexpr const char* kApiOrigin = "https://www.tone3000.com";
// The catalog the Select flow shows. `menubar=true` adds the back / forward /
// close bar TONE3000 recommends for popup windows and in-app browsers;
// `preview=true` lets the user audition tones in the page before picking one,
// which is the closest thing to "listen before you download" that doesn't
// involve loading a model into the running chain.
constexpr int kCallbackTimeoutSeconds = 300;
constexpr int kModelChoiceTimeoutSeconds = 600;
constexpr int kHttpTimeoutSeconds = 25;
constexpr int kDownloadTimeoutSeconds = 120;
// The public landing page we show in the browser tab that the redirect ends
// up in. Kept as one self-contained string: no fonts, no images, no scripts,
// nothing that could hang if the machine is offline by then.
constexpr const char* kLandingHtml =
    "<!doctype html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>AmpForge</title><style>"
    "html,body{height:100%;margin:0;background:#141418;color:#ebebf0;"
    "font-family:-apple-system,Segoe UI,Roboto,Helvetica,Arial,sans-serif;}"
    "body{display:flex;align-items:center;justify-content:center;}"
    "main{max-width:30rem;padding:2rem;text-align:center;}"
    "h1{font-size:1.1rem;letter-spacing:.18em;text-transform:uppercase;"
    "color:#5aaaff;margin:0 0 1rem;font-weight:600;}"
    "p{margin:.35rem 0;line-height:1.5;color:#9a9aa4;font-size:.95rem;}"
    "strong{color:#ebebf0;font-weight:600;}"
    "</style></head><body><main>"
    "<h1>AmpForge</h1>"
    "<p><strong>You're done in the browser.</strong></p>"
    "<p>Close this tab and go back to AmpForge.</p>"
    "</main></body></html>";

// ------------------------------------------------------------ small helpers

std::string toLower(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool startsWith(const std::string& s, const char* prefix)
{
    return s.rfind(prefix, 0) == 0;
}

// API payloads normally carry absolute model/page URLs, but a relative path
// (or a protocol-relative one) is easy to imagine and would otherwise fail
// deep inside curl with an unhelpful message. Resolve everything against the
// API origin so callers only ever see a URL curl can use.
std::string absoluteApiUrl(const std::string& url)
{
    if (url.empty())
        return url;
    if (startsWith(url, "https://") || startsWith(url, "http://"))
        return url;
    if (startsWith(url, "//"))
        return "https:" + url;
    if (url[0] == '/')
        return std::string(kApiOrigin) + url;
    return std::string(kApiOrigin) + "/" + url;
}

bool endsWithNoCase(const std::string& s, const std::string& suffix)
{
    if (s.size() < suffix.size())
        return false;
    return toLower(s.substr(s.size() - suffix.size())) == toLower(suffix);
}

// Like endsWithNoCase(), but looks at the URL's path only: TONE3000 hands
// out some downloads as signed CDN links whose extension is followed by a
// `?token=...` query, which a plain suffix check would miss.
bool urlPathEndsWith(const std::string& url, const std::string& suffix)
{
    const std::size_t cut = url.find_first_of("?#");
    const std::string path = (cut == std::string::npos) ? url : url.substr(0, cut);
    return endsWithNoCase(path, suffix);
}

std::string trim(const std::string& s)
{
    const std::size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    const std::size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

std::string shellQuote(const std::string& value)
{
#if defined(_WIN32)
    std::string out = "\"";
    for (char c : value)
    {
        // cmd.exe only needs care around quotes; paths and URLs we pass never
        // contain one, but escaping keeps this future-proof.
        if (c == '"')
            out += "\\\"";
        else
            out += c;
    }
    out += '"';
    return out;
#else
    std::string out = "'";
    for (char c : value)
    {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    out += '\'';
    return out;
#endif
}

// cURL config files treat these as escapes inside double quotes, so a value
// that may contain either has to be escaped before being wrapped.
std::string curlConfigValue(const std::string& value)
{
    std::string out;
    out.reserve(value.size() + 8);
    for (char c : value)
    {
        if (c == '\\' || c == '"')
            out += '\\';
        out += c;
    }
    return out;
}

// Paths go into curl config files on Windows too; forward slashes keep the
// config grammar out of it entirely (Win32 APIs and curl both accept them).
std::string withForwardSlashes(std::string path)
{
    std::replace(path.begin(), path.end(), '\\', '/');
    return path;
}

// ------------------------------------------------------- base64url (RFC 4648)

std::string base64Url(const unsigned char* data, std::size_t size)
{
    static const char* alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve((size + 2) / 3 * 4);

    std::size_t i = 0;
    for (; i + 2 < size; i += 3)
    {
        const std::uint32_t v = (static_cast<std::uint32_t>(data[i]) << 16) |
                                (static_cast<std::uint32_t>(data[i + 1]) << 8) |
                                static_cast<std::uint32_t>(data[i + 2]);
        out += alphabet[(v >> 18) & 0x3F];
        out += alphabet[(v >> 12) & 0x3F];
        out += alphabet[(v >> 6) & 0x3F];
        out += alphabet[v & 0x3F];
    }

    if (i < size)
    {
        std::uint32_t v = static_cast<std::uint32_t>(data[i]) << 16;
        if (i + 1 < size)
            v |= static_cast<std::uint32_t>(data[i + 1]) << 8;
        out += alphabet[(v >> 18) & 0x3F];
        out += alphabet[(v >> 12) & 0x3F];
        out += (i + 1 < size) ? alphabet[(v >> 6) & 0x3F] : '=';
        out += '=';
    }

    // base64url drops the padding; PKCE verifiers and challenges are defined
    // without it, and TONE3000's own client does the same.
    while (!out.empty() && out.back() == '=')
        out.pop_back();
    return out;
}

// ------------------------------------------------------------- SHA-256

inline std::uint32_t rotr32(std::uint32_t x, int n)
{
    return (x >> n) | (x << (32 - n));
}

// Textbook SHA-256 (FIPS 180-4). Only used for the PKCE challenge, where the
// input is a 43-character verifier - the speed of a table-based variant is
// irrelevant.
std::array<unsigned char, 32> sha256(const std::string& data)
{
    static const std::uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

    std::uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                          0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};

    std::vector<unsigned char> message(data.begin(), data.end());
    const std::uint64_t bitLength = static_cast<std::uint64_t>(message.size()) * 8u;
    message.push_back(0x80);
    while ((message.size() % 64) != 56)
        message.push_back(0x00);
    for (int i = 7; i >= 0; --i)
        message.push_back(static_cast<unsigned char>((bitLength >> (i * 8)) & 0xFF));

    for (std::size_t offset = 0; offset < message.size(); offset += 64)
    {
        std::uint32_t w[64];
        for (int i = 0; i < 16; ++i)
        {
            const unsigned char* p = &message[offset + static_cast<std::size_t>(i) * 4];
            w[i] = (static_cast<std::uint32_t>(p[0]) << 24) |
                   (static_cast<std::uint32_t>(p[1]) << 16) |
                   (static_cast<std::uint32_t>(p[2]) << 8) |
                   static_cast<std::uint32_t>(p[3]);
        }
        for (int i = 16; i < 64; ++i)
        {
            const std::uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        std::uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];

        for (int i = 0; i < 64; ++i)
        {
            const std::uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            const std::uint32_t ch = (e & f) ^ ((~e) & g);
            const std::uint32_t temp1 = hh + s1 + ch + k[i] + w[i];
            const std::uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = s0 + maj;

            hh = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }

        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    std::array<unsigned char, 32> out{};
    for (int i = 0; i < 8; ++i)
    {
        out[static_cast<std::size_t>(i) * 4 + 0] = static_cast<unsigned char>((h[i] >> 24) & 0xFF);
        out[static_cast<std::size_t>(i) * 4 + 1] = static_cast<unsigned char>((h[i] >> 16) & 0xFF);
        out[static_cast<std::size_t>(i) * 4 + 2] = static_cast<unsigned char>((h[i] >> 8) & 0xFF);
        out[static_cast<std::size_t>(i) * 4 + 3] = static_cast<unsigned char>(h[i] & 0xFF);
    }
    return out;
}

std::vector<unsigned char> randomBytes(std::size_t count)
{
    // One RNG seeded from the OS's entropy source; the PKCE verifier only
    // needs to be unpredictable, and 32 bytes from this is far past that bar.
    static std::mutex rngMutex;
    static std::mt19937_64 rng([] {
        std::random_device device;
        std::seed_seq seed{device(), device(), device(), device(),
                           static_cast<unsigned int>(
                               std::chrono::high_resolution_clock::now().time_since_epoch().count())};
        return std::mt19937_64(seed);
    }());

    std::vector<unsigned char> out(count);
    std::lock_guard<std::mutex> lock(rngMutex);
    for (std::size_t i = 0; i < count; ++i)
        out[i] = static_cast<unsigned char>(rng() & 0xFF);
    return out;
}

std::string randomBase64Url(std::size_t bytes)
{
    const std::vector<unsigned char> raw = randomBytes(bytes);
    return base64Url(raw.data(), raw.size());
}

std::string urlEncode(const std::string& value)
{
    static const char* digits = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : value)
    {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            out += static_cast<char>(c);
        else
        {
            out += '%';
            out += digits[c >> 4];
            out += digits[c & 0x0F];
        }
    }
    return out;
}

std::string urlDecode(const std::string& value)
{
    std::string out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i)
    {
        if (value[i] == '%' && i + 2 < value.size())
        {
            const auto hexValue = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int hi = hexValue(value[i + 1]);
            const int lo = hexValue(value[i + 2]);
            if (hi >= 0 && lo >= 0)
            {
                out += static_cast<char>((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out += (value[i] == '+') ? ' ' : value[i];
    }
    return out;
}

using QueryParams = std::vector<std::pair<std::string, std::string>>;

QueryParams parseQueryString(const std::string& query)
{
    QueryParams params;
    std::size_t start = 0;
    while (start <= query.size())
    {
        const std::size_t amp = query.find('&', start);
        const std::string pair = query.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
        if (!pair.empty())
        {
            const std::size_t equals = pair.find('=');
            if (equals == std::string::npos)
                params.emplace_back(urlDecode(pair), std::string());
            else
                params.emplace_back(urlDecode(pair.substr(0, equals)), urlDecode(pair.substr(equals + 1)));
        }
        if (amp == std::string::npos)
            break;
        start = amp + 1;
    }
    return params;
}

std::string queryValue(const QueryParams& params, const char* key)
{
    for (const auto& param : params)
    {
        if (param.first == key)
            return param.second;
    }
    return {};
}

// ---------------------------------------------------------------- JSON reader

// A DOM-lite JSON reader. The payloads here are a few kilobytes at most
// (token responses, one tone, its models), so a recursive-descent parser that
// builds the whole tree is the least error-prone option - far better than the
// substring matching UpdateChecker uses for GitHub's flat release objects,
// which would fall apart on nested tone/model objects and escaped titles.
struct JsonValue
{
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolean = false;
    double number = 0.0;
    std::string text;
    std::vector<JsonValue> items;
    std::vector<std::pair<std::string, JsonValue>> fields;

    const JsonValue* field(const std::string& key) const
    {
        for (const auto& entry : fields)
        {
            if (entry.first == key)
                return &entry.second;
        }
        return nullptr;
    }

    std::string stringField(const std::string& key, const std::string& fallback = {}) const
    {
        const JsonValue* value = field(key);
        if (value == nullptr)
            return fallback;
        if (value->type == Type::String)
            return value->text;
        if (value->type == Type::Number)
        {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%g", value->number);
            return buf;
        }
        return fallback;
    }

    double numberField(const std::string& key, double fallback = 0.0) const
    {
        const JsonValue* value = field(key);
        if (value == nullptr)
            return fallback;
        if (value->type == Type::Number)
            return value->number;
        if (value->type == Type::String)
            return std::atof(value->text.c_str());
        return fallback;
    }

    const std::vector<JsonValue>* arrayField(const std::string& key) const
    {
        const JsonValue* value = field(key);
        return (value != nullptr && value->type == Type::Array) ? &value->items : nullptr;
    }
};

class JsonParser
{
public:
    JsonParser(const std::string& source, std::size_t begin, std::size_t end)
        : data(source), pos(begin), limit(end) {}

    bool parse(JsonValue& out)
    {
        skipWhitespace();
        if (!parseValue(out, 0))
            return false;
        skipWhitespace();
        return true;
    }

    const std::string& error() const { return errorText; }

private:
    const std::string& data;
    std::size_t pos = 0;
    std::size_t limit = 0;
    std::string errorText;

    void skipWhitespace()
    {
        while (pos < limit)
        {
            const char c = data[pos];
            if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
                break;
            ++pos;
        }
    }

    bool fail(const char* why)
    {
        if (errorText.empty())
            errorText = why;
        return false;
    }

    bool parseValue(JsonValue& out, int depth)
    {
        if (depth > 64)
            return fail("object nesting is too deep");
        skipWhitespace();
        if (pos >= limit)
            return fail("unexpected end of response");

        switch (data[pos])
        {
        case '{': return parseObject(out, depth);
        case '[': return parseArray(out, depth);
        case '"': out.type = JsonValue::Type::String; return parseString(out.text);
        case 't':
            if (data.compare(pos, 4, "true") == 0) { pos += 4; out.type = JsonValue::Type::Bool; out.boolean = true; return true; }
            return fail("invalid literal");
        case 'f':
            if (data.compare(pos, 5, "false") == 0) { pos += 5; out.type = JsonValue::Type::Bool; out.boolean = false; return true; }
            return fail("invalid literal");
        case 'n':
            if (data.compare(pos, 4, "null") == 0) { pos += 4; out.type = JsonValue::Type::Null; return true; }
            return fail("invalid literal");
        default:
            return parseNumber(out);
        }
    }

    bool parseObject(JsonValue& out, int depth)
    {
        out.type = JsonValue::Type::Object;
        ++pos; // '{'
        skipWhitespace();
        if (pos < limit && data[pos] == '}')
        {
            ++pos;
            return true;
        }

        while (pos < limit)
        {
            skipWhitespace();
            if (pos >= limit || data[pos] != '"')
                return fail("expected a key");
            std::string key;
            if (!parseString(key))
                return false;

            skipWhitespace();
            if (pos >= limit || data[pos] != ':')
                return fail("expected ':'");
            ++pos;

            JsonValue value;
            if (!parseValue(value, depth + 1))
                return false;
            out.fields.emplace_back(std::move(key), std::move(value));

            skipWhitespace();
            if (pos >= limit)
                return fail("unterminated object");
            if (data[pos] == ',')
            {
                ++pos;
                continue;
            }
            if (data[pos] == '}')
            {
                ++pos;
                return true;
            }
            return fail("expected ',' or '}'");
        }
        return fail("unterminated object");
    }

    bool parseArray(JsonValue& out, int depth)
    {
        out.type = JsonValue::Type::Array;
        ++pos; // '['
        skipWhitespace();
        if (pos < limit && data[pos] == ']')
        {
            ++pos;
            return true;
        }

        while (pos < limit)
        {
            JsonValue value;
            if (!parseValue(value, depth + 1))
                return false;
            out.items.push_back(std::move(value));

            skipWhitespace();
            if (pos >= limit)
                return fail("unterminated array");
            if (data[pos] == ',')
            {
                ++pos;
                continue;
            }
            if (data[pos] == ']')
            {
                ++pos;
                return true;
            }
            return fail("expected ',' or ']'");
        }
        return fail("unterminated array");
    }

    bool parseString(std::string& out)
    {
        out.clear();
        ++pos; // opening quote

        while (pos < limit)
        {
            const char c = data[pos++];
            if (c == '"')
                return true;

            if (c != '\\')
            {
                out += c;
                continue;
            }

            if (pos >= limit)
                break;
            const char escape = data[pos++];
            switch (escape)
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
                unsigned int codePoint = 0;
                if (!parseHex4(codePoint))
                    return false;
                // Surrogate pairs: a title with an emoji arrives as two
                // \u escapes, and encoding them separately would produce
                // invalid UTF-8 that NanoVG renders as a replacement glyph.
                if (codePoint >= 0xD800 && codePoint <= 0xDBFF && pos + 1 < limit &&
                    data[pos] == '\\' && data[pos + 1] == 'u')
                {
                    const std::size_t saved = pos;
                    pos += 2;
                    unsigned int low = 0;
                    if (parseHex4(low) && low >= 0xDC00 && low <= 0xDFFF)
                    {
                        codePoint = 0x10000 + ((codePoint - 0xD800) << 10) + (low - 0xDC00);
                    }
                    else
                    {
                        pos = saved;
                    }
                }
                appendUtf8(out, codePoint);
                break;
            }
            default:
                return fail("invalid escape");
            }
        }
        return fail("unterminated string");
    }

    bool parseHex4(unsigned int& value)
    {
        if (pos + 4 > limit)
            return fail("truncated \\u escape");
        value = 0;
        for (int i = 0; i < 4; ++i)
        {
            const char c = data[pos++];
            value <<= 4;
            if (c >= '0' && c <= '9')      value |= static_cast<unsigned int>(c - '0');
            else if (c >= 'a' && c <= 'f') value |= static_cast<unsigned int>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') value |= static_cast<unsigned int>(c - 'A' + 10);
            else return fail("invalid \\u escape");
        }
        return true;
    }

    static void appendUtf8(std::string& out, unsigned int codePoint)
    {
        if (codePoint < 0x80)
        {
            out += static_cast<char>(codePoint);
        }
        else if (codePoint < 0x800)
        {
            out += static_cast<char>(0xC0 | (codePoint >> 6));
            out += static_cast<char>(0x80 | (codePoint & 0x3F));
        }
        else if (codePoint < 0x10000)
        {
            out += static_cast<char>(0xE0 | (codePoint >> 12));
            out += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (codePoint & 0x3F));
        }
        else
        {
            out += static_cast<char>(0xF0 | (codePoint >> 18));
            out += static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (codePoint & 0x3F));
        }
    }

    bool parseNumber(JsonValue& out)
    {
        const std::size_t start = pos;
        if (pos < limit && (data[pos] == '-' || data[pos] == '+'))
            ++pos;
        while (pos < limit && ((data[pos] >= '0' && data[pos] <= '9') || data[pos] == '.' ||
                               data[pos] == 'e' || data[pos] == 'E' ||
                               data[pos] == '-' || data[pos] == '+'))
            ++pos;
        if (pos == start)
            return fail("unexpected character");

        out.type = JsonValue::Type::Number;
        out.number = std::atof(data.substr(start, pos - start).c_str());
        return true;
    }
};

bool parseJsonDocument(const std::string& text, JsonValue& out)
{
    JsonParser parser(text, 0, text.size());
    return parser.parse(out);
}

// ---------------------------------------------------------------- filesystem

std::string homeDir()
{
    // Same precedence as ChainUI::getUserHomeDir(): HOME first (the only
    // variable set on Linux/macOS), then the Windows-native ones.
    if (const char* home = std::getenv("HOME"))
        return home;
    if (const char* profile = std::getenv("USERPROFILE"))
        return profile;
    if (const char* appdata = std::getenv("APPDATA"))
        return appdata;
    return ".";
}

std::string configDir()
{
    const std::string dir = homeDir() + "/.config/ampforge";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::string tokenFilePath()
{
    return configDir() + "/tone3000.json";
}

std::string jsonEscape(const std::string& value)
{
    std::string out;
    out.reserve(value.size() + 8);
    for (char c : value)
    {
        switch (c)
        {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:
            if (static_cast<unsigned char>(c) < 0x20)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
                out += buf;
            }
            else
            {
                out += c;
            }
            break;
        }
    }
    return out;
}

// Writes a file with the tightest permissions the platform lets us ask for:
// 0600 on POSIX (the token file lives here), ordinary per-user ACLs on
// Windows (everything under %USERPROFILE% is already user-private).
bool writePrivateFile(const std::string& path, const std::string& content)
{
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        if (!file.is_open())
            return false;
        file.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!file.good())
            return false;
    }
#if !defined(_WIN32)
    ::chmod(path.c_str(), S_IRUSR | S_IWUSR);
#endif
    return true;
}

std::string currentDateStamp()
{
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char buf[16];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d", &local);
    return buf;
}

// Strips anything a filesystem (or a URL bar) would object to. TONE3000 model
// names routinely contain "/" and ":" (mic positions, "SM57 1in"), so this
// runs on every download and on nothing else.
std::string sanitizeFilename(const std::string& name)
{
    std::string out;
    for (char c : name)
    {
        const unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '-' || c == '_' || c == ' ' || c == '.')
            out += c;
        else
            out += '_';
    }
    out = trim(out);
    // Windows refuses names that end in a dot or space, and an all-empty
    // name would leave us with the extension only.
    while (!out.empty() && (out.back() == '.' || out.back() == ' '))
        out.pop_back();
    if (out.empty())
        out = "model";
    // Keep well clear of the 255-byte filename limit once the folder path,
    // " (2)" duplicate marker and extension are added.
    if (out.size() > 96)
        out.resize(96);
    return out;
}

// Picks a path inside `dir` that doesn't collide with an existing file:
// "Tone.nam", "Tone (2).nam", "Tone (3).nam", ...
std::string uniquePath(const std::string& dir, const std::string& baseName, const std::string& extension)
{
    const std::filesystem::path folder(dir);
    std::filesystem::path candidate = folder / (baseName + extension);
    int counter = 2;
    std::error_code ec;
    while (std::filesystem::exists(candidate, ec) && counter < 1000)
    {
        candidate = folder / (baseName + " (" + std::to_string(counter) + ")" + extension);
        ++counter;
    }
    return candidate.string();
}

// ------------------------------------------------------------------ process

bool runCommandCapture(const std::string& command, std::string& output)
{
    output.clear();

#if defined(_WIN32)
    FILE* pipe = _popen(command.c_str(), "rb");
#else
    FILE* pipe = ::popen(command.c_str(), "r");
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
            if (output.size() > 8 * 1024 * 1024)
                break;
        }
        if (read < sizeof(buffer) && (std::feof(pipe) != 0 || std::ferror(pipe) != 0))
            break;
    }

    const int status = AMPFORGE_PCLOSE(pipe);
#if defined(_WIN32)
    return status == 0;
#else
    return status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

// Every request is described in a config file rather than on the command
// line: the access token must not be readable from another process's command
// line (`ps`, Task Manager), and URLs for downloads can be signed.
// Returns the curl exit status plus whatever went to stdout; stderr is left
// alone (curl's own messages are not useful to the user).
struct CurlResult
{
    bool ran = false;      // the process started and exited
    int exitCode = 0;
    std::string output;    // stdout (body plus the --write-out tail)
    std::string configPath;
};

CurlResult runCurl(const std::string& configBody, const std::string& extraArgs)
{
    CurlResult result;

    std::error_code ec;
    std::filesystem::path tempDir = std::filesystem::temp_directory_path(ec);
    if (ec)
        tempDir = std::filesystem::path(homeDir());

    static std::mutex counterMutex;
    static unsigned long counter = 0;
    unsigned long id = 0;
    {
        std::lock_guard<std::mutex> lock(counterMutex);
        id = ++counter;
    }

    const std::string configPath =
        (tempDir / ("ampforge-tone3000-" + std::to_string(id) + "-" + randomBase64Url(6) + ".cfg")).string();
    if (!writePrivateFile(configPath, configBody))
        return result;

    result.configPath = configPath;

    std::string command = "curl -sS -L --config " + shellQuote(configPath);
#if defined(_WIN32)
    command += " 2>NUL";
#else
    command += " 2>/dev/null";
#endif
    command += extraArgs;

    result.ran = runCommandCapture(command, result.output);
    std::error_code removeEc;
    std::filesystem::remove(configPath, removeEc);
    return result;
}

// Splits curl's "--write-out" tail ("<body>\n<http code>") off the output.
long long splitHttpStatus(std::string& output)
{
    if (output.size() < 4)
        return 0;

    // curl writes the write-out text immediately after the body, without a
    // newline of its own - we asked for "\n%{http_code}", so the status is
    // the text after the last newline.
    const std::size_t newline = output.find_last_of("\r\n");
    if (newline == std::string::npos)
        return 0;

    const std::string tail = trim(output.substr(newline + 1));
    if (tail.empty() || tail.find_first_not_of("0123456789") != std::string::npos)
        return 0;

    output.erase(newline);
    return std::atoll(tail.c_str());
}

struct HttpResult
{
    long long status = 0;
    std::string body;
    std::string transportError; // non-empty when the request never completed
};

HttpResult httpGetJson(const std::string& url, const std::string& token)
{
    HttpResult result;

    std::string config;
    config += "silent\n";
    config += "show-error\n";
    config += "max-time = " + std::to_string(kHttpTimeoutSeconds) + "\n";
    config += "url = \"" + curlConfigValue(url) + "\"\n";
    config += "header = \"Accept: application/json\"\n";
    config += "header = \"User-Agent: AmpForge/" AMPFORGE_VERSION "\"\n";
    if (!token.empty())
        config += "header = \"Authorization: Bearer " + curlConfigValue(token) + "\"\n";

    CurlResult curl = runCurl(config, " --write-out " + shellQuote("\\n%{http_code}"));
    if (!curl.ran)
    {
        result.transportError = "curl_missing";
        return result;
    }

    result.status = splitHttpStatus(curl.output);
    result.body = curl.output;
    if (result.status == 0)
        result.transportError = "no_response";
    return result;
}

HttpResult httpPostForm(const std::string& url, const std::vector<std::pair<std::string, std::string>>& fields)
{
    HttpResult result;

    std::string config;
    config += "silent\n";
    config += "show-error\n";
    config += "max-time = " + std::to_string(kHttpTimeoutSeconds) + "\n";
    config += "url = \"" + curlConfigValue(url) + "\"\n";
    config += "header = \"Accept: application/json\"\n";
    config += "header = \"User-Agent: AmpForge/" AMPFORGE_VERSION "\"\n";
    for (const auto& field : fields)
        config += "data-urlencode = \"" + curlConfigValue(field.first + "=" + field.second) + "\"\n";

    CurlResult curl = runCurl(config, " --write-out " + shellQuote("\\n%{http_code}"));
    if (!curl.ran)
    {
        result.transportError = "curl_missing";
        return result;
    }

    result.status = splitHttpStatus(curl.output);
    result.body = curl.output;
    if (result.status == 0)
        result.transportError = "no_response";
    return result;
}

// Downloads `url` into `path`. `progressBytes` is updated by a watcher thread
// while curl runs, so the dialog can show movement on a multi-megabyte NAM
// instead of a frozen "Downloading...".
bool httpDownloadFile(const std::string& url, const std::string& token, const std::string& path,
                      std::atomic<long long>* progressBytes, std::string& error)
{
    std::string config;
    config += "silent\n";
    config += "show-error\n";
    config += "max-time = " + std::to_string(kDownloadTimeoutSeconds) + "\n";
    config += "url = \"" + curlConfigValue(url) + "\"\n";
    config += "header = \"Accept: application/octet-stream\"\n";
    config += "header = \"User-Agent: AmpForge/" AMPFORGE_VERSION "\"\n";
    if (!token.empty())
        config += "header = \"Authorization: Bearer " + curlConfigValue(token) + "\"\n";

    std::atomic<bool> stopWatcher{false};
    std::thread watcher;
    if (progressBytes != nullptr)
    {
        watcher = std::thread([&stopWatcher, progressBytes, path] {
            std::error_code ec;
            while (!stopWatcher.load())
            {
                const auto size = std::filesystem::file_size(path, ec);
                if (!ec)
                    progressBytes->store(static_cast<long long>(size));
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
            }
        });
    }

    CurlResult curl = runCurl(config,
                              " --output " + shellQuote(withForwardSlashes(path)) +
                              " --write-out " + shellQuote("\\n%{http_code}"));

    stopWatcher.store(true);
    if (watcher.joinable())
        watcher.join();

    long long status = splitHttpStatus(curl.output);
    std::error_code sizeEc;
    const auto finalSize = std::filesystem::file_size(path, sizeEc);
    if (progressBytes != nullptr && !sizeEc)
        progressBytes->store(static_cast<long long>(finalSize));

    if (!curl.ran)
    {
        error = "curl_missing";
        return false;
    }
    if (status < 200 || status >= 300)
    {
        error = "http_" + std::to_string(status);
        return false;
    }
    if (sizeEc || finalSize == 0)
    {
        error = "empty_file";
        return false;
    }

    return true;
}

// ------------------------------------------------------------------- tokens

struct StoredTokens
{
    std::string access;
    std::string refresh;
    long long expiresAt = 0; // Unix seconds
    std::string account;     // "@handle"
    bool onboarded = false;

    bool usable() const { return !access.empty() && !refresh.empty(); }
};

std::mutex& tokenFileMutex()
{
    static std::mutex mutex;
    return mutex;
}

StoredTokens readStoredTokens()
{
    std::lock_guard<std::mutex> lock(tokenFileMutex());

    StoredTokens tokens;
    std::ifstream file(tokenFilePath(), std::ios::binary);
    if (!file.is_open())
        return tokens;

    std::string contents((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    JsonValue root;
    if (!parseJsonDocument(contents, root))
        return tokens;

    tokens.access = root.stringField("access_token");
    tokens.refresh = root.stringField("refresh_token");
    tokens.expiresAt = static_cast<long long>(root.numberField("expires_at", 0.0));
    tokens.account = root.stringField("account");
    const JsonValue* onboarded = root.field("onboarded");
    tokens.onboarded = onboarded != nullptr && onboarded->type == JsonValue::Type::Bool && onboarded->boolean;
    return tokens;
}

void writeStoredTokens(const StoredTokens& tokens)
{
    std::lock_guard<std::mutex> lock(tokenFileMutex());

    std::string json = "{\n";
    json += "  \"access_token\": \"" + jsonEscape(tokens.access) + "\",\n";
    json += "  \"refresh_token\": \"" + jsonEscape(tokens.refresh) + "\",\n";
    json += "  \"expires_at\": " + std::to_string(tokens.expiresAt) + ",\n";
    json += "  \"account\": \"" + jsonEscape(tokens.account) + "\",\n";
    json += "  \"onboarded\": " + std::string(tokens.onboarded ? "true" : "false") + "\n";
    json += "}\n";
    writePrivateFile(tokenFilePath(), json);
}

void clearStoredTokens()
{
    std::lock_guard<std::mutex> lock(tokenFileMutex());
    std::error_code ec;
    std::filesystem::remove(tokenFilePath(), ec);
}

long long nowSeconds()
{
    return static_cast<long long>(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
}

// ----------------------------------------------------------- loopback server

class LoopbackListener
{
public:
    ~LoopbackListener() { stop(); }

    bool start()
    {
#if defined(_WIN32)
        static std::once_flag winsockOnce;
        std::call_once(winsockOnce, [] {
            WSADATA data;
            WSAStartup(MAKEWORD(2, 2), &data);
        });
#endif

        handle = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (handle == kInvalidSocketHandle)
            return false;

        int reuse = 1;
        ::setsockopt(handle, SOL_SOCKET, SO_REUSEADDR,
                     reinterpret_cast<const char*>(&reuse), sizeof(reuse));

        sockaddr_in address{};
        address.sin_family = AF_INET;
        // No leading `::` on htonl/ntohs: they are plain functions on
        // Windows and Linux, but macros on macOS (<sys/_endian.h>), where
        // `::htonl(...)` would expand into an invalid `::__DARWIN_OSSwap...`.
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // 127.0.0.1 only
        address.sin_port = 0;                             // ephemeral port
        if (::bind(handle, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
        {
            stop();
            return false;
        }
        if (::listen(handle, 4) != 0)
        {
            stop();
            return false;
        }

        sockaddr_in bound{};
#if defined(_WIN32)
        int boundLength = sizeof(bound);
#else
        socklen_t boundLength = sizeof(bound);
#endif
        if (::getsockname(handle, reinterpret_cast<sockaddr*>(&bound), &boundLength) != 0)
        {
            stop();
            return false;
        }
        portNumber = static_cast<int>(ntohs(bound.sin_port));
        return portNumber > 0;
    }

    void stop()
    {
        if (handle != kInvalidSocketHandle)
        {
#if defined(_WIN32)
            ::closesocket(handle);
#else
            ::close(handle);
#endif
            handle = kInvalidSocketHandle;
        }
    }

    int port() const { return portNumber; }

    // Blocks until the redirect arrives. Returns 1 on a callback (query is
    // set without the leading '?'), 0 on timeout, -1 when cancelled. Any
    // other request the browser makes (/favicon.ico, /) gets a short 404 and
    // the loop keeps waiting.
    int wait(int timeoutMs, const std::atomic<bool>& cancelFlag, std::string& query)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

        while (!cancelFlag.load() && std::chrono::steady_clock::now() < deadline)
        {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(handle, &readSet);
            timeval timeout{};
            timeout.tv_sec = 0;
            timeout.tv_usec = 150000;

#if defined(_WIN32)
            const int ready = ::select(0, &readSet, nullptr, nullptr, &timeout);
#else
            const int ready = ::select(handle + 1, &readSet, nullptr, nullptr, &timeout);
#endif
            if (ready <= 0)
                continue;

            SocketHandle client = ::accept(handle, nullptr, nullptr);
            if (client == kInvalidSocketHandle)
                continue;

            // A browser writes its request line immediately. A local process
            // that connects and then says nothing must not hold this worker
            // for the whole five-minute window, so give recv a short leash.
#if defined(_WIN32)
            DWORD receiveTimeoutMs = 2000;
            ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                         reinterpret_cast<const char*>(&receiveTimeoutMs), sizeof(receiveTimeoutMs));
#else
            timeval receiveTimeout{};
            receiveTimeout.tv_sec = 2;
            ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &receiveTimeout, sizeof(receiveTimeout));
#endif

            std::string request;
            char buffer[2048];
            while (request.find("\r\n\r\n") == std::string::npos && request.size() < 8192)
            {
                const int received = static_cast<int>(::recv(client, buffer, sizeof(buffer), 0));
                if (received <= 0)
                    break;
                request.append(buffer, static_cast<std::size_t>(received));
            }

            // Only the first request line matters: "GET /?code=... HTTP/1.1".
            const std::size_t lineEnd = request.find("\r\n");
            const std::string line = request.substr(0, lineEnd == std::string::npos ? request.size() : lineEnd);
            std::string path;
            {
                const std::size_t firstSpace = line.find(' ');
                const std::size_t secondSpace = line.find(' ', firstSpace == std::string::npos ? 0 : firstSpace + 1);
                if (firstSpace != std::string::npos && secondSpace != std::string::npos)
                    path = line.substr(firstSpace + 1, secondSpace - firstSpace - 1);
            }

            const std::size_t questionMark = path.find('?');
            const std::string candidate = (questionMark == std::string::npos) ? std::string() : path.substr(questionMark + 1);

            const bool isCallback = !candidate.empty() &&
                                    (candidate.find("code=") != std::string::npos ||
                                     candidate.find("error=") != std::string::npos ||
                                     candidate.find("canceled=") != std::string::npos);

            if (isCallback)
            {
                respond(client, 200, kLandingHtml);
                query = candidate;
                stop();
                return 1;
            }

            respond(client, 404, "<!doctype html><title>404</title>");
            closeClient(client);
        }

        return cancelFlag.load() ? -1 : 0;
    }

private:
    SocketHandle handle = kInvalidSocketHandle;
    int portNumber = 0;

    static void respond(SocketHandle client, int status, const char* body)
    {
        const std::string payload = body;
        std::string header = "HTTP/1.1 " + std::to_string(status) + (status == 200 ? " OK" : " Not Found") + "\r\n";
        header += "Content-Type: text/html; charset=utf-8\r\n";
        header += "Cache-Control: no-store\r\n";
        header += "Connection: close\r\n";
        header += "Content-Length: " + std::to_string(payload.size()) + "\r\n\r\n";
        header += payload;

        std::size_t sent = 0;
        while (sent < header.size())
        {
            const int written = static_cast<int>(::send(client, header.data() + sent,
                                                       static_cast<int>(header.size() - sent), 0));
            if (written <= 0)
                break;
            sent += static_cast<std::size_t>(written);
        }
        closeClient(client);
    }

    static void closeClient(SocketHandle client)
    {
#if defined(_WIN32)
        ::closesocket(client);
#else
        ::close(client);
#endif
    }
};

// ------------------------------------------------------------ PKCE + OAuth

struct PkcePair
{
    std::string verifier;
    std::string challenge;
    std::string state;
};

PkcePair makePkcePair()
{
    PkcePair pair;
    // RFC 7636: 43-128 characters from the unreserved set. base64url of 32
    // random bytes is 43 characters of exactly that alphabet.
    pair.verifier = randomBase64Url(32);
    const std::array<unsigned char, 32> digest = sha256(pair.verifier);
    pair.challenge = base64Url(digest.data(), digest.size());
    pair.state = randomBase64Url(16);
    return pair;
}

std::string buildAuthorizeUrl(AssetKind kind, const std::string& redirectUri, const PkcePair& pkce)
{
    std::string url = std::string(kApiOrigin) + "/api/v1/oauth/authorize";
    url += "?client_id=" + urlEncode(AMPFORGE_TONE3000_CLIENT_ID);
    url += "&redirect_uri=" + urlEncode(redirectUri);
    url += "&response_type=code";
    url += "&code_challenge=" + urlEncode(pkce.challenge);
    url += "&code_challenge_method=S256";
    url += "&state=" + urlEncode(pkce.state);
    url += "&prompt=select_tone";
    url += "&format=";
    url += (kind == AssetKind::Nam) ? "nam" : "ir";
    url += "&menubar=true";
    url += "&preview=true";
    return url;
}

// Only the API origin gets the bearer token. A `model_url` is payload data,
// and TONE3000 serves the actual bytes either from their own API
// (/api/v1/models/<id>/download/...) or from a CDN that signs the URL itself
// - sending our token to whatever host the payload names would leak it to
// any bug or hostile response. Matches the rule the reference plugin's
// model_url_auth_tests.cpp enforces.
bool isTone3000ApiUrl(const std::string& url)
{
    if (!startsWith(url, "https://"))
        return false;

    const std::size_t hostStart = std::string("https://").size();
    std::size_t hostEnd = url.find_first_of("/?#", hostStart);
    if (hostEnd == std::string::npos)
        hostEnd = url.size();

    std::string host = toLower(url.substr(hostStart, hostEnd - hostStart));
    // Strip a userinfo section and any port; neither is ever part of the
    // origin check (`user@host` and `host:443` both reduce to `host`).
    const std::size_t at = host.rfind('@');
    if (at != std::string::npos)
        host.erase(0, at + 1);
    const std::size_t colon = host.find(':');
    if (colon != std::string::npos)
        host.erase(colon);

    return host == "www.tone3000.com" || host == "tone3000.com";
}

bool looksLikeNamHeader(const std::string& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open())
        return false;

    std::string prefix(4096, '\0');
    file.read(&prefix[0], static_cast<std::streamsize>(prefix.size()));
    prefix.resize(static_cast<std::size_t>(file.gcount()));

    const std::size_t brace = prefix.find('{');
    if (brace == std::string::npos)
        return false;
    return prefix.find("\"architecture\"", brace) != std::string::npos;
}

bool looksLikeWavHeader(const std::string& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open())
        return false;

    char header[12] = {};
    file.read(header, sizeof(header));
    if (file.gcount() != static_cast<std::streamsize>(sizeof(header)))
        return false;

    return std::memcmp(header, "RIFF", 4) == 0 && std::memcmp(header + 8, "WAVE", 4) == 0;
}

// ---------------------------------------------------------- sidecar metadata

std::string sidecarPathFor(const std::string& filePath)
{
    return filePath + ".ampforge.json";
}

void writeSidecar(const std::string& filePath, const ToneDetails& tone, const ModelEntry& model)
{
    std::string json = "{\n";
    json += "  \"source\": \"tone3000\",\n";
    json += "  \"tone_id\": " + std::to_string(tone.id) + ",\n";
    json += "  \"title\": \"" + jsonEscape(tone.title) + "\",\n";
    json += "  \"creator\": \"" + jsonEscape(tone.creator) + "\",\n";
    json += "  \"gear\": \"" + jsonEscape(tone.gear) + "\",\n";
    json += "  \"page_url\": \"" + jsonEscape(tone.pageUrl) + "\",\n";
    json += "  \"model_id\": " + std::to_string(model.id) + ",\n";
    json += "  \"model_name\": \"" + jsonEscape(model.name) + "\",\n";
    json += "  \"architecture\": \"" + jsonEscape(model.architecture) + "\",\n";
    json += "  \"size\": \"" + jsonEscape(model.size) + "\",\n";
    json += "  \"downloaded_at\": \"" + currentDateStamp() + "\"\n";
    json += "}\n";
    writePrivateFile(sidecarPathFor(filePath), json);
}

// Finds `"key"` in `text` starting at `from` and reads the string value that
// follows it. Used only for .nam headers, which are read as a bounded prefix
// rather than parsed whole (the weight arrays are megabytes of numbers we
// have no use for).
bool findStringValue(const std::string& text, const char* key, std::string& out, std::size_t from = 0)
{
    const std::string needle = std::string("\"") + key + "\"";
    std::size_t pos = text.find(needle, from);
    if (pos == std::string::npos)
        return false;

    pos = text.find(':', pos + needle.size());
    if (pos == std::string::npos)
        return false;
    pos = text.find('"', pos + 1);
    if (pos == std::string::npos)
        return false;

    JsonParser parser(text, pos, text.size());
    JsonValue value;
    if (!parser.parse(value) || value.type != JsonValue::Type::String)
        return false;
    out = value.text;
    return true;
}

bool findNumberValue(const std::string& text, const char* key, double& out, std::size_t from = 0)
{
    const std::string needle = std::string("\"") + key + "\"";
    std::size_t pos = text.find(needle, from);
    if (pos == std::string::npos)
        return false;
    pos = text.find(':', pos + needle.size());
    if (pos == std::string::npos)
        return false;
    ++pos;
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r' || text[pos] == '\n'))
        ++pos;

    const std::size_t start = pos;
    while (pos < text.size() && (std::isdigit(static_cast<unsigned char>(text[pos])) ||
                                 text[pos] == '.' || text[pos] == '-' || text[pos] == '+' ||
                                 text[pos] == 'e' || text[pos] == 'E'))
        ++pos;
    if (pos == start)
        return false;

    out = std::atof(text.substr(start, pos - start).c_str());
    return true;
}

// Locates the balanced `{ ... }` block that follows `"metadata"`. Returns the
// bounds of the contents (not including the braces) so the scalar keys inside
// can be read without tripping over `config`'s nested objects elsewhere in
// the file.
bool findObjectBlock(const std::string& text, const char* key, std::size_t& begin, std::size_t& end)
{
    const std::string needle = std::string("\"") + key + "\"";
    std::size_t pos = text.find(needle);
    if (pos == std::string::npos)
        return false;
    pos = text.find('{', pos + needle.size());
    if (pos == std::string::npos)
        return false;

    int depth = 0;
    bool inString = false;
    bool escaped = false;
    for (std::size_t i = pos; i < text.size(); ++i)
    {
        const char c = text[i];
        if (inString)
        {
            if (escaped)
                escaped = false;
            else if (c == '\\')
                escaped = true;
            else if (c == '"')
                inString = false;
            continue;
        }

        if (c == '"')
            inString = true;
        else if (c == '{')
            ++depth;
        else if (c == '}')
        {
            if (--depth == 0)
            {
                begin = pos + 1;
                end = i;
                return true;
            }
        }
    }
    return false;
}

std::string modelArchitectureLabel(const JsonValue& model)
{
    const JsonValue* architecture = model.field("architecture");
    if (architecture == nullptr)
        return {};

    if (architecture->type == JsonValue::Type::String)
    {
        const std::string value = toLower(architecture->text);
        if (value == "a1" || value == "1") return "A1";
        if (value == "a2" || value == "2") return "A2";
        if (!value.empty())
            return architecture->text;
        return {};
    }
    if (architecture->type == JsonValue::Type::Number)
    {
        if (architecture->number == 1.0) return "A1";
        if (architecture->number == 2.0) return "A2";
    }
    return {};
}

std::string modelSizeLabel(const JsonValue& model)
{
    std::string size = model.stringField("size");
    if (size.empty())
        size = model.stringField("model_size");
    if (size.empty())
        return {};
    if (!size.empty())
        size[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(size[0])));
    return size;
}

ToneDetails parseTone(const JsonValue& root)
{
    ToneDetails tone;
    tone.id = static_cast<int>(root.numberField("id", 0.0));
    tone.title = root.stringField("title");
    tone.description = root.stringField("description");
    tone.gear = root.stringField("gear");
    tone.format = root.stringField("format");
    tone.pageUrl = absoluteApiUrl(root.stringField("url"));

    if (const JsonValue* user = root.field("user"))
    {
        if (user->type == JsonValue::Type::Object)
        {
            const std::string username = user->stringField("username");
            if (!username.empty())
                tone.creator = "@" + username;
            else
                tone.creator = user->stringField("display_name");
        }
    }

    if (tone.pageUrl.empty() && tone.id > 0)
        tone.pageUrl = std::string(kApiOrigin) + "/tones/" + std::to_string(tone.id);

    return tone;
}

ModelEntry parseModel(const JsonValue& model)
{
    ModelEntry entry;
    entry.id = static_cast<int>(model.numberField("id", 0.0));
    entry.name = model.stringField("name");
    entry.url = absoluteApiUrl(model.stringField("model_url"));
    entry.architecture = modelArchitectureLabel(model);
    entry.size = modelSizeLabel(model);
    entry.bytes = static_cast<long long>(model.numberField("file_size", 0.0));
    if (entry.name.empty())
        entry.name = "Model " + std::to_string(entry.id);
    return entry;
}

// A tone's models come back as `{ data: [ ... ] }`. Older payloads could also
// put them directly in the tone (the select flow's `{ ...tone, models }`), so
// both shapes are accepted.
std::vector<ModelEntry> parseModels(const JsonValue& root, bool rootIsList)
{
    const std::vector<JsonValue>* list = nullptr;
    if (rootIsList)
        list = &root.items;
    else if (const std::vector<JsonValue>* data = root.arrayField("data"))
        list = data;
    else if (const std::vector<JsonValue>* models = root.arrayField("models"))
        list = models;

    std::vector<ModelEntry> out;
    if (list == nullptr)
        return out;
    for (const JsonValue& item : *list)
    {
        if (item.type != JsonValue::Type::Object)
            continue;
        ModelEntry entry = parseModel(item);
        if (!entry.url.empty())
            out.push_back(std::move(entry));
    }
    return out;
}

} // namespace

// ------------------------------------------------------------------ library

std::string Client::libraryDir(AssetKind kind)
{
    const std::string dir = configDir() + ((kind == AssetKind::Nam) ? "/models" : "/irs");
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

bool Client::readNamInfo(const std::string& path, LibraryEntry& out)
{
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open())
        return false;

    // 64 KB is far past the end of the metadata object for every .nam this
    // has been checked against (header + metadata are in the first few
    // hundred bytes); the weights that follow are deliberately never read.
    std::string prefix(64 * 1024, '\0');
    file.read(&prefix[0], static_cast<std::streamsize>(prefix.size()));
    prefix.resize(static_cast<std::size_t>(file.gcount()));

    if (prefix.find('{') == std::string::npos)
        return false;

    findStringValue(prefix, "architecture", out.architecture);

    double sampleRate = 0.0;
    if (findNumberValue(prefix, "sample_rate", sampleRate))
        out.sampleRate = static_cast<int>(sampleRate + 0.5);

    std::size_t metaBegin = 0, metaEnd = 0;
    if (findObjectBlock(prefix, "metadata", metaBegin, metaEnd))
    {
        const std::string metadata = prefix.substr(metaBegin, metaEnd - metaBegin);
        findStringValue(metadata, "name", out.namName);
        findStringValue(metadata, "modeled_by", out.namModeledBy);
        findStringValue(metadata, "gear", out.namGear);
        findStringValue(metadata, "tone_type", out.namToneType);
    }

    return !out.architecture.empty();
}

namespace {

// How the Library finds .nam files the user already has on their PC, and why
// it is written the way it is:
//
// - Only four well-known folders are walked (Desktop, Documents, Downloads,
//   Music), plus the same four inside any OneDrive folder under the home
//   directory, plus whatever paths Linux's xdg-user-dirs recorded for those
//   four folders in $XDG_CONFIG_HOME/user-dirs.dirs (localized names such as
//   `~/Belgeler` or `~/İndirilenler`). A full-home recursive search would hit
//   the AmpForge build tree (whose _deps checkout ships example models),
//   game/DAW caches and AppData, turning a quick scan into a multi-second
//   disk crawl that lists files the user never asked for. The four folders
//   are where people actually put downloaded NAM packs, and OneDrive is
//   where Windows often *redirects* Desktop/Documents behind their back - so
//   both spellings are needed, and on Linux so are the XDG ones.
// - On macOS none of those are walked, only the folders the user added (see
//   kScanCommonFolders): reading them pops up a permission prompt for each.
// - Hidden entries and the obvious build/vendor folder names are skipped,
//   and symlinks/junctions are not followed (both for loops and because a
//   redirected folder would otherwise be walked twice).
// - Depth is capped (a pack like "NAM TONLARI/amp/capture.nam" nests two or
//   three levels; five is already generous) and a total entry budget keeps a
//   pathologically huge Downloads folder from stalling the UI thread.
// - The result is cached for kLocalScanSeconds. The Library tab re-scans the
//   two TONE3000 folders every couple of seconds (so downloads appear right
//   away), but walking the user's folders and parsing headers only has to
//   happen when the cache is cold or while the user is actively looking at
//   the tab after a new file has had time to land.
#if defined(__APPLE__)
constexpr bool kScanCommonFolders = false;
#else
constexpr bool kScanCommonFolders = true;
#endif
constexpr int kLocalScanMaxDepth = 5;
constexpr int kLocalScanEntryBudget = 30000;
constexpr auto kLocalScanSeconds = std::chrono::seconds(15);
std::atomic<bool> localScanOutdated{false}; // a folder was just added: don't wait for the cache

bool startsWithNoCase(const std::string& value, const char* prefix)
{
    const std::size_t n = std::strlen(prefix);
    if (value.size() < n)
        return false;
    for (std::size_t i = 0; i < n; ++i)
    {
        if (std::tolower(static_cast<unsigned char>(value[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i])))
            return false;
    }
    return true;
}

bool shouldSkipLocalDir(const std::string& name)
{
    // Dot-folders (.git, .cache, .config, ...), build output and dependency
    // checkouts - none of those are the user's model collection.
    if (name.empty() || name[0] == '.')
        return true;
    const std::string lower = toLower(name);
    if (lower == "appdata" || lower == "_deps" || lower == "cmakefiles" ||
        lower == "node_modules" || lower == "venv" || lower == "__pycache__" ||
        lower == "site-packages")
        return true;
    // build, build-native, build-windows, cmake-build-debug, out-of-tree
    // build directories are all named with a "build" or "cmake-build" prefix.
    return startsWithNoCase(lower, "build") || startsWithNoCase(lower, "cmake-build") ||
           startsWithNoCase(lower, "out-of-tree");
}

// Decodes one KEY="value" assignment from ~/.config/user-dirs.dirs - the
// shell-style file xdg-user-dirs-update writes on Linux desktops to record
// where the user's localized folders actually live. Only $HOME/${HOME}
// expansion and the usual backslash escapes inside double quotes are
// handled; that is all xdg-user-dirs writes, and a full shell parser would
// be the wrong tool for a config file we never execute. Returns false for a
// missing key, an empty/disabled entry, or anything that does not resolve
// to an absolute path (single-quoted values are taken literally).
bool readXdgUserDir(const std::string& contents, const char* key, const std::string& home, std::string& out)
{
    std::size_t lineStart = 0;
    while (lineStart <= contents.size())
    {
        std::size_t lineEnd = contents.find('\n', lineStart);
        if (lineEnd == std::string::npos)
            lineEnd = contents.size();
        const std::string line = trim(contents.substr(lineStart, lineEnd - lineStart));
        lineStart = lineEnd + 1;
        if (line.empty() || line[0] == '#')
            continue;

        const std::size_t eq = line.find('=');
        if (eq == std::string::npos || trim(line.substr(0, eq)) != key)
            continue;

        std::string raw = trim(line.substr(eq + 1));
        if (raw.size() >= 2 && raw.front() == '\'' && raw.back() == '\'')
        {
            out = raw.substr(1, raw.size() - 2);
            return !out.empty() && out[0] == '/';
        }
        if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"')
            raw = raw.substr(1, raw.size() - 2);

        std::string value;
        value.reserve(raw.size());
        for (std::size_t i = 0; i < raw.size(); ++i)
        {
            if (raw[i] == '\\' && i + 1 < raw.size())
            {
                // Escaped character is literal, including a `\$` that must
                // not start a $HOME expansion.
                value += raw[++i];
                continue;
            }
            if (raw[i] == '$')
            {
                if (raw.compare(i, 7, "${HOME}") == 0)
                {
                    value += home;
                    i += 6;
                    continue;
                }
                if (raw.compare(i, 5, "$HOME") == 0)
                {
                    const bool nameContinues =
                        i + 5 < raw.size() &&
                        (std::isalnum(static_cast<unsigned char>(raw[i + 5])) || raw[i + 5] == '_');
                    if (!nameContinues)
                    {
                        value += home;
                        i += 4;
                        continue;
                    }
                }
            }
            value += raw[i];
        }
        out = value;
        return !out.empty() && out[0] == '/';
    }
    return false;
}

std::vector<std::string> localScanRoots()
{
    const std::string home = homeDir();
    static const char* const kCommonFolders[] = { "Desktop", "Documents", "Downloads", "Music" };

    std::vector<std::string> roots;
    const auto normalizeRoot = [](std::string path) {
        std::string normalized = std::filesystem::path(path).lexically_normal().string();
        while (normalized.size() > 1 &&
               (normalized.back() == '/' || normalized.back() == '\\'))
            normalized.pop_back();
        return normalized;
    };
    const std::string normalizedHome = normalizeRoot(home);
    const auto addRoot = [&roots, &normalizedHome, &normalizeRoot](const std::string& path) {
        if (path.empty())
            return;
        const std::string normalized = normalizeRoot(path);
        // xdg-user-dirs disables a folder by pointing it at $HOME (possibly
        // with a trailing slash); walking the whole home directory is
        // exactly what this scan avoids. "/" is refused for the same reason.
        if (normalized == normalizedHome || normalized == "/" || normalized == "\\")
            return;
        if (std::find(roots.begin(), roots.end(), normalized) == roots.end())
            roots.push_back(normalized);
    };

    // Folders the user listed, one per line, for captures kept elsewhere.
    std::ifstream extra(configDir() + "/library_folders.txt");
    std::string line;
    while (std::getline(extra, line))
    {
        line = trim(line);
        if (line.empty() || line[0] == '#')
            continue;
        if (line[0] == '~')
            line = home + line.substr(1);
        addRoot(line);
    }

    // macOS asks for permission once per common folder, all at once and for
    // the whole folder. Only look in the folders the user picked there.
    if (!kScanCommonFolders)
        return roots;

    for (const char* folder : kCommonFolders)
        addRoot(home + "/" + folder);

#if !defined(_WIN32)
    // Linux desktops localize the four well-known folders (`~/Belgeler`,
    // `~/İndirilenler`, ...) and record the real paths in
    // $XDG_CONFIG_HOME/user-dirs.dirs (normally ~/.config). Reading that
    // file lets the Library find models inside the folders users actually
    // see in their file manager, without spawning `xdg-user-dir` or
    // assuming English names. English-named folders are still scanned
    // above, for users who never ran xdg-user-dirs / have no such file.
    const char* xdgConfigHome = std::getenv("XDG_CONFIG_HOME");
    const std::string xdgConfigDir =
        (xdgConfigHome && *xdgConfigHome) ? std::string(xdgConfigHome) : home + "/.config";
    std::ifstream userDirs(xdgConfigDir + "/user-dirs.dirs", std::ios::binary);
    if (userDirs.is_open())
    {
        const std::string contents((std::istreambuf_iterator<char>(userDirs)),
                                   std::istreambuf_iterator<char>());
        static const char* const kXdgKeys[] = {
            "XDG_DESKTOP_DIR", "XDG_DOCUMENTS_DIR", "XDG_DOWNLOAD_DIR", "XDG_MUSIC_DIR"};
        for (const char* key : kXdgKeys)
        {
            std::string dir;
            if (readXdgUserDir(contents, key, home, dir))
                addRoot(dir);
        }
    }
#endif

    // OneDrive's own folder name is localized on some Windows installs
    // ("OneDrive", "OneDrive - Personal", "OneDrive - <company>"), but always
    // starts with "OneDrive". Only the top level of the home directory is
    // checked - it's a handful of entries.
    std::error_code ec;
    std::filesystem::directory_iterator it(home, std::filesystem::directory_options::skip_permission_denied, ec);
    if (!ec)
    {
        for (const auto& item : it)
        {
            std::error_code itemEc;
            if (!item.is_directory(itemEc))
                continue;
            const std::string name = item.path().filename().string();
            if (!startsWithNoCase(name, "onedrive"))
                continue;
            for (const char* folder : kCommonFolders)
                addRoot(item.path().string() + "/" + folder);
        }
    }

    return roots;
}

// Collects paths of every regular *.nam file under `roots`, bounded by depth
// and the entry budget. No file contents are read here - that happens in
// buildEntry() only for files the walk actually found.
std::vector<std::string> collectLocalNamPaths(const std::vector<std::string>& roots)
{
    std::vector<std::string> found;
    int visited = 0;

    for (const std::string& root : roots)
    {
        std::error_code rootEc;
        if (!std::filesystem::is_directory(root, rootEc))
            continue;

        std::vector<std::pair<std::string, int>> stack;
        stack.push_back({ root, 0 });

        while (!stack.empty() && visited < kLocalScanEntryBudget)
        {
            const std::string dir = stack.back().first;
            const int depth = stack.back().second;
            stack.pop_back();

            std::error_code ec;
            std::filesystem::directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, ec);
            if (ec)
                continue;

            for (const auto& item : it)
            {
                if (++visited > kLocalScanEntryBudget)
                    break;

                std::error_code itemEc;
                // Symlinks and junctions are skipped outright: following them
                // risks cycles and, on Windows, double-walking a folder that
                // is already covered by another root (Desktop -> OneDrive).
                if (item.is_symlink(itemEc))
                    continue;

                if (item.is_directory(itemEc))
                {
                    if (depth >= kLocalScanMaxDepth)
                        continue;
                    const std::string name = item.path().filename().string();
                    if (shouldSkipLocalDir(name))
                        continue;
                    stack.push_back({ item.path().string(), depth + 1 });
                }
                else if (item.is_regular_file(itemEc))
                {
                    const std::string name = item.path().filename().string();
                    if (endsWithNoCase(name, ".nam"))
                        found.push_back(item.path().string());
                }
            }
        }
    }
    return found;
}

// One entry's worth of metadata, shared by the TONE3000 folders and the local
// .nam walk: sidecar first (that's where TONE3000's tone title/creator/page
// live), then the .nam file's own JSON header, then - if there's still no
// date - the file's mtime. `local` only tags the entry; everything else is
// identical so both sources show the same details and load the same way.
bool buildLibraryEntry(const std::string& path, bool local, LibraryEntry& entry)
{
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec))
        return false;

    const std::filesystem::path fsPath(path);
    const std::string name = fsPath.filename().string();
    const bool isNam = endsWithNoCase(name, ".nam");
    if (local && !isNam)
        return false; // local discovery only lists NAM models (any .wav would match IRs)

    entry = LibraryEntry{};
    entry.path = path;
    entry.local = local;
    entry.kind = isNam ? AssetKind::Nam : AssetKind::Ir;
    entry.bytes = static_cast<long long>(std::filesystem::file_size(fsPath, ec));
    if (ec)
        entry.bytes = 0;
    entry.title = fsPath.stem().string();

    // Sidecar written by us at download time - the only place the TONE3000
    // tone title / creator / page URL live.
    std::ifstream sidecar(sidecarPathFor(path), std::ios::binary);
    if (sidecar.is_open())
    {
        std::string contents((std::istreambuf_iterator<char>(sidecar)),
                             std::istreambuf_iterator<char>());
        JsonValue root;
        if (parseJsonDocument(contents, root))
        {
            const std::string title = root.stringField("title");
            if (!title.empty())
                entry.title = title;
            entry.creator = root.stringField("creator");
            entry.gear = root.stringField("gear");
            entry.pageUrl = root.stringField("page_url");
            entry.modelName = root.stringField("model_name");
            entry.size = root.stringField("size");
            entry.addedAt = root.stringField("downloaded_at");
            const std::string architecture = root.stringField("architecture");
            if (!architecture.empty())
                entry.architecture = architecture;
        }
    }

    if (isNam)
    {
        LibraryEntry namInfo;
        if (Client::readNamInfo(path, namInfo))
        {
            if (entry.architecture.empty())
                entry.architecture = namInfo.architecture;
            entry.sampleRate = namInfo.sampleRate;
            entry.namName = namInfo.namName;
            entry.namModeledBy = namInfo.namModeledBy;
            entry.namGear = namInfo.namGear;
            entry.namToneType = namInfo.namToneType;
            if (entry.modelName.empty() && !namInfo.namName.empty())
                entry.modelName = namInfo.namName;
        }
    }

    if (entry.addedAt.empty())
    {
        // Files the user dropped into a folder themselves have no sidecar;
        // the file's own mtime is the next best thing.
        const auto modified = std::filesystem::last_write_time(fsPath, ec);
        if (!ec)
        {
            // file_time_type has no portable conversion to system_clock
            // before C++20's clock_cast; the relative offset from "now" is
            // the standard workaround.
            const auto offset = modified - std::filesystem::file_time_type::clock::now();
            const auto systemTime =
                std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                    std::chrono::system_clock::now() + offset);
            const std::time_t asTime = std::chrono::system_clock::to_time_t(systemTime);
            std::tm localTm{};
#if defined(_WIN32)
            localtime_s(&localTm, &asTime);
#else
            localtime_r(&asTime, &localTm);
#endif
            char buf[16];
            std::strftime(buf, sizeof(buf), "%Y-%m-%d", &localTm);
            entry.addedAt = buf;
        }
    }

    return true;
}

// Field-building helper for the local walk below.
std::vector<LibraryEntry> buildLocalEntries()
{
    const std::vector<std::string> paths = collectLocalNamPaths(localScanRoots());
    std::vector<LibraryEntry> entries;
    entries.reserve(paths.size());

    // The same file can be reachable through two roots on a machine where a
    // folder is linked/mounted in more than one place; keyed comparison keeps
    // one row per file. Lower-cased with forward slashes because Windows
    // paths are case-insensitive and DPF paths can mix separators.
    std::vector<std::string> seenKeys;
    seenKeys.reserve(paths.size());
    const auto pathKey = [](const std::string& path) {
        std::string key = toLower(path);
        for (char& c : key)
            if (c == '\\')
                c = '/';
        return key;
    };

    for (const std::string& path : paths)
    {
        const std::string key = pathKey(path);
        if (std::find(seenKeys.begin(), seenKeys.end(), key) != seenKeys.end())
            continue;
        seenKeys.push_back(key);

        LibraryEntry entry;
        if (buildLibraryEntry(path, true, entry))
            entries.push_back(std::move(entry));
    }
    return entries;
}

} // namespace

std::vector<LibraryEntry> Client::scanLibrary()
{
    // --- TONE3000 download folders: always read fresh, they only ever hold a
    // few dozen files and a finished download has to show up on the very next
    // scan without waiting for the local cache's TTL.
    std::vector<LibraryEntry> entries;
    const auto scanTone3000Folder = [&entries](AssetKind kind) {
        const std::string dir = libraryDir(kind);
        std::error_code ec;
        std::filesystem::directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, ec);
        if (ec)
            return;

        for (const auto& item : it)
        {
            std::error_code entryEc;
            if (!item.is_regular_file(entryEc))
                continue;

            const std::string path = item.path().string();
            const std::string name = item.path().filename().string();
            if (!endsWithNoCase(name, ".nam") && !endsWithNoCase(name, ".wav"))
                continue;

            LibraryEntry entry;
            if (buildLibraryEntry(path, false, entry))
                entries.push_back(std::move(entry));
        }
    };

    scanTone3000Folder(AssetKind::Nam);
    scanTone3000Folder(AssetKind::Ir);

    // --- .nam files already on the PC: cached for kLocalScanSeconds. The
    // Library tab calls scanLibrary() every few seconds while it's visible;
    // without this cache every one of those ticks would walk four user
    // folders and re-open every .nam header.
    struct LocalCache
    {
        std::mutex mutex;
        std::chrono::steady_clock::time_point refreshedAt{};
        bool valid = false;
        std::vector<LibraryEntry> entries;
    };
    static LocalCache cache;

    std::vector<LibraryEntry> localEntries;
    {
        std::lock_guard<std::mutex> lock(cache.mutex);
        const auto now = std::chrono::steady_clock::now();
        if (localScanOutdated.exchange(false) || !cache.valid || now - cache.refreshedAt >= kLocalScanSeconds)
        {
            cache.entries = buildLocalEntries();
            cache.refreshedAt = now;
            cache.valid = true;
        }
        localEntries = cache.entries;
    }

    // A file the user copied into a scanned folder *and* that already sits in
    // the TONE3000 folder (or was found via two roots before the cache
    // existed) should only show once - the TONE3000 copy wins, since it's the
    // one with the sidecar/title.
    const auto normalized = [](const std::string& path) {
        std::string key = toLower(path);
        for (char& c : key)
            if (c == '\\')
                c = '/';
        return key;
    };
    std::vector<std::string> seen;
    seen.reserve(entries.size() + localEntries.size());
    for (const LibraryEntry& entry : entries)
        seen.push_back(normalized(entry.path));
    for (LibraryEntry& entry : localEntries)
    {
        const std::string key = normalized(entry.path);
        if (std::find(seen.begin(), seen.end(), key) != seen.end())
            continue;
        seen.push_back(key);
        entries.push_back(std::move(entry));
    }

    std::sort(entries.begin(), entries.end(), [](const LibraryEntry& a, const LibraryEntry& b) {
        // Newest first; the sidecar date is day-granular, so ties fall back
        // to the path to keep the order stable between scans.
        if (a.addedAt != b.addedAt)
            return a.addedAt > b.addedAt;
        return a.path < b.path;
    });

    if (entries.size() > 400)
        entries.resize(400);
    return entries;
}

// ------------------------------------------------------------ OS integration

void Client::openUrl(const std::string& url)
{
    if (!startsWith(url, "https://") && !startsWith(url, "http://"))
        return;

#if defined(_WIN32)
    ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#elif defined(__APPLE__)
    const std::string command = "open " + shellQuote(url) + " >/dev/null 2>&1 &";
    std::system(command.c_str());
#else
    // xdg-open is the standard entry point; sensible-browser is the Debian
    // fallback for minimal installs that don't pull in xdg-utils.
    const std::string command =
        "(xdg-open " + shellQuote(url) + " >/dev/null 2>&1 || "
        "sensible-browser " + shellQuote(url) + " >/dev/null 2>&1) &";
    std::system(command.c_str());
#endif
}

void Client::openLibraryFolder(AssetKind kind)
{
    openFolderPath(libraryDir(kind));
}

bool Client::canPickFolder()
{
#if defined(_WIN32)
    return false;
#else
    return true;
#endif
}

std::string Client::pickFolder()
{
    std::string output;
#if defined(__APPLE__)
    runCommandCapture("osascript -e 'activate' -e 'POSIX path of (choose folder with prompt "
                      "\"Choose a folder with NAM files\")' 2>/dev/null", output);
#elif !defined(_WIN32)
    runCommandCapture("if command -v zenity >/dev/null 2>&1; then "
                      "zenity --file-selection --directory 2>/dev/null; "
                      "else kdialog --getexistingdirectory ~ 2>/dev/null; fi", output);
#endif
    output = trim(output);
    while (output.size() > 1 && output.back() == '/')
        output.pop_back();
    return output;
}

void Client::addLibraryFolder(const std::string& dir)
{
    const std::string path = configDir() + "/library_folders.txt";
    std::string contents;
    {
        std::ifstream in(path, std::ios::binary);
        contents.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    if (("\n" + contents + "\n").find("\n" + dir + "\n") != std::string::npos)
        return;

    std::error_code ec;
    std::filesystem::create_directories(configDir(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::app);
    if (!contents.empty() && contents.back() != '\n')
        out << '\n';
    out << dir << '\n';
    out.close();
    localScanOutdated = true;
}

void Client::openFolderPath(const std::string& dir)
{
    if (dir.empty())
        return;

#if defined(_WIN32)
    // explorer.exe wants backslashes; the rest of the tree uses whatever the
    // platform hands it, but this one API is picky.
    std::string windowsPath = dir;
    std::replace(windowsPath.begin(), windowsPath.end(), '/', '\\');
    ShellExecuteA(nullptr, "open", windowsPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#elif defined(__APPLE__)
    std::system(("open " + shellQuote(dir)).c_str());
#else
    std::system(("xdg-open " + shellQuote(dir) + " >/dev/null 2>&1 &").c_str());
#endif
}

bool Client::configured()
{
    return AMPFORGE_TONE3000_CLIENT_ID[0] != '\0';
}

// ------------------------------------------------------------------- client

struct Client::Impl
{
    mutable std::mutex mutex;
    Snapshot snapshot;
    std::thread worker;
    std::atomic<bool> cancelFlag{false};
    std::atomic<bool> running{false};
    std::atomic<long long> downloadProgress{0};
    std::atomic<std::uint64_t> revisionCounter{1};

    std::mutex choiceMutex;
    std::condition_variable choiceCv;
    int chosenIndex = -1;
    bool choiceMade = false;

    Impl()
    {
        snapshot.revision = revisionCounter.fetch_add(1);
    }

    ~Impl()
    {
        cancelFlag.store(true);
        {
            std::lock_guard<std::mutex> lock(choiceMutex);
            choiceCv.notify_all();
        }
        // The worker holds a shared_ptr to this object, so this destructor
        // only runs once the worker is done - but a std::thread that is still
        // joinable at destruction would call std::terminate, so detach.
        if (worker.joinable())
            worker.detach();
    }

    void publish(const std::function<void(Snapshot&)>& mutate)
    {
        std::lock_guard<std::mutex> lock(mutex);
        mutate(snapshot);
        snapshot.revision = revisionCounter.fetch_add(1);
    }

    void setStatus(Phase phase, const std::string& status)
    {
        publish([phase, &status](Snapshot& s) {
            s.phase = phase;
            s.status = status;
            s.error.clear();
            s.errorKind = ErrorKind::None;
        });
    }

    void fail(ErrorKind kind, const std::string& message)
    {
        publish([kind, &message](Snapshot& s) {
            s.phase = Phase::Error;
            s.errorKind = kind;
            s.error = message;
            s.status.clear();
        });
    }

    void resetToIdle(const std::string& note)
    {
        publish([note](Snapshot& s) {
            s.phase = Phase::Idle;
            s.errorKind = ErrorKind::None;
            s.error.clear();
            s.status = note;
            s.savedPath.clear();
            s.tone = ToneDetails{};
            s.chosenModel = -1;
            s.downloadedBytes = 0;
        });
    }

    // Refreshes the access token when it is within a minute of expiring.
    // Returns false (and reports Auth) when the session is gone.
    bool ensureAccessToken(StoredTokens& tokens, std::string& error, ErrorKind& errorKind)
    {
        if (!tokens.usable())
        {
            error = "Not signed in to TONE3000 yet.";
            errorKind = ErrorKind::Auth;
            return false;
        }

        if (tokens.expiresAt - 60 > nowSeconds())
            return true;

        const HttpResult response = httpPostForm(
            std::string(kApiOrigin) + "/api/v1/oauth/token",
            {{"grant_type", "refresh_token"},
             {"refresh_token", tokens.refresh},
             {"client_id", AMPFORGE_TONE3000_CLIENT_ID}});

        if (!response.transportError.empty())
        {
            error = "Couldn't reach TONE3000. Check your internet connection.";
            errorKind = ErrorKind::Network;
            return false;
        }
        if (response.status < 200 || response.status >= 300)
        {
            clearStoredTokens();
            tokens = StoredTokens{};
            publish([](Snapshot& s) {
                s.signedIn = false;
                s.account.clear();
            });
            error = "Your TONE3000 session expired. Please sign in again.";
            errorKind = ErrorKind::Auth;
            return false;
        }

        JsonValue root;
        if (!parseJsonDocument(response.body, root))
        {
            error = "TONE3000 returned an unexpected answer.";
            errorKind = ErrorKind::Response;
            return false;
        }

        tokens.access = root.stringField("access_token");
        tokens.refresh = root.stringField("refresh_token", tokens.refresh);
        tokens.expiresAt = nowSeconds() + static_cast<long long>(root.numberField("expires_in", 3600.0));
        if (tokens.access.empty())
        {
            error = "TONE3000 returned an unexpected answer.";
            errorKind = ErrorKind::Response;
            return false;
        }

        writeStoredTokens(tokens);
        return true;
    }

    // One authenticated API GET, with a friendlier error for the common
    // cases. `label` is used in the fallback message ("getTone" etc.).
    bool apiGet(const std::string& path, StoredTokens& tokens, JsonValue& out,
                std::string& error, ErrorKind& errorKind, const char* label)
    {
        if (!ensureAccessToken(tokens, error, errorKind))
            return false;

        const std::string url = std::string(kApiOrigin) + path;
        HttpResult response = httpGetJson(url, tokens.access);

        if (!response.transportError.empty())
        {
            error = "Couldn't reach TONE3000. Check your internet connection.";
            errorKind = ErrorKind::Network;
            return false;
        }
        if (response.status == 401)
        {
            // The token expired between our check and the request; one
            // forced refresh, then give up.
            tokens.expiresAt = 0;
            if (!ensureAccessToken(tokens, error, errorKind))
                return false;
            response = httpGetJson(url, tokens.access);
        }
        if (response.status < 200 || response.status >= 300)
        {
            char message[96];
            std::snprintf(message, sizeof(message),
                          "TONE3000 couldn't answer that request (HTTP %lld).", response.status);
            error = message;
            errorKind = ErrorKind::Response;
            (void)label;
            return false;
        }
        if (!parseJsonDocument(response.body, out))
        {
            error = "TONE3000 returned something that didn't look like JSON.";
            errorKind = ErrorKind::Response;
            return false;
        }
        return true;
    }

    void run(AssetKind kind);

    // The wait-for-a-model-pick half of run(), split out to keep the flow
    // readable.
    int waitForChoice(int timeoutSeconds)
    {
        std::unique_lock<std::mutex> lock(choiceMutex);
        choiceCv.wait_for(lock, std::chrono::seconds(timeoutSeconds),
                          [this] { return choiceMade || cancelFlag.load(); });
        if (cancelFlag.load())
            return -1;
        if (!choiceMade)
            return -2; // timed out
        return chosenIndex;
    }
};

void Client::Impl::run(AssetKind kind)
{
    running.store(true);

    // run() has no early-return cleanup path: every branch publishes a final
    // phase and returns, and `running` is cleared here once.
    struct RunningGuard
    {
        std::atomic<bool>& flag;
        ~RunningGuard() { flag.store(false); }
    } guard{running};

    publish([kind](Snapshot& s) {
        s.phase = Phase::Starting;
        s.kind = kind;
        s.error.clear();
        s.errorKind = ErrorKind::None;
        s.status = "Preparing a secure sign-in...";
        s.savedPath.clear();
        s.tone = ToneDetails{};
        s.chosenModel = -1;
        s.downloadedBytes = 0;
        s.authorizeUrl.clear();
    });
    downloadProgress.store(0);

    if (!Client::configured())
    {
        fail(ErrorKind::NotConfigured,
             "This build has no TONE3000 app key, so the integration is unavailable. "
             "See the README's TONE3000 section for how to add one.");
        return;
    }

    StoredTokens tokens = readStoredTokens();
    publish([&tokens](Snapshot& s) {
        s.signedIn = tokens.usable();
        s.account = tokens.account;
        s.onboarded = tokens.onboarded;
    });

    LoopbackListener listener;
    if (!listener.start())
    {
        fail(ErrorKind::Listener,
             "Couldn't open a local port for the sign-in reply. Close the other "
             "AmpForge window (or whatever else is holding it) and try again.");
        return;
    }

    const PkcePair pkce = makePkcePair();
    const std::string redirectUri = "http://localhost:" + std::to_string(listener.port()) + "/";
    const std::string authorizeUrl = buildAuthorizeUrl(kind, redirectUri, pkce);

    if (cancelFlag.load())
    {
        resetToIdle("Cancelled.");
        return;
    }

    Client::openUrl(authorizeUrl);

    publish([kind, &authorizeUrl](Snapshot& s) {
        s.phase = Phase::WaitingForBrowser;
        s.authorizeUrl = authorizeUrl;
        if (kind == AssetKind::Nam)
            s.status = "Waiting for your NAM pick in the browser...";
        else
            s.status = "Waiting for your IR pick in the browser...";
    });

    std::string query;
    const int callbackResult = listener.wait(kCallbackTimeoutSeconds * 1000, cancelFlag, query);
    if (callbackResult == -1)
    {
        resetToIdle("Cancelled. Nothing was changed.");
        return;
    }
    if (callbackResult == 0)
    {
        fail(ErrorKind::Timeout,
             "TONE3000 didn't send an answer back in time. Nothing was downloaded - try again.");
        return;
    }

    const QueryParams params = parseQueryString(query);
    const std::string returnedState = queryValue(params, "state");
    const std::string code = queryValue(params, "code");
    const std::string oauthError = queryValue(params, "error");
    const std::string canceled = queryValue(params, "canceled");
    const int toneId = std::atoi(queryValue(params, "tone_id").c_str());

    // A canceled redirect is not a failure and must be handled before the
    // state check: TONE3000's docs say the close button still includes a
    // `code` when the user was already signed in, and a missing/opaque state
    // must not turn a plain cancel into a scary error. Nothing is exchanged
    // or downloaded on this path, so there is nothing to protect.
    if (canceled == "true")
    {
        resetToIdle("Cancelled on TONE3000. Nothing was changed.");
        return;
    }

    if (returnedState != pkce.state)
    {
        fail(ErrorKind::Callback,
             "The sign-in reply didn't match this attempt. Nothing was changed - try again.");
        return;
    }
    if (!oauthError.empty())
    {
        fail(ErrorKind::Callback, "TONE3000 reported a problem: " + oauthError + ".");
        return;
    }
    if (code.empty())
    {
        fail(ErrorKind::Callback, "TONE3000 sent an answer without a sign-in code. Try again.");
        return;
    }
    if (cancelFlag.load())
    {
        resetToIdle("Cancelled. Nothing was changed.");
        return;
    }

    // ---- code -> token
    setStatus(Phase::LoadingTone, "Signing in to TONE3000...");
    const HttpResult tokenResponse = httpPostForm(
        std::string(kApiOrigin) + "/api/v1/oauth/token",
        {{"grant_type", "authorization_code"},
         {"code", code},
         {"code_verifier", pkce.verifier},
         {"redirect_uri", redirectUri},
         {"client_id", AMPFORGE_TONE3000_CLIENT_ID}});

    if (!tokenResponse.transportError.empty())
    {
        fail(ErrorKind::Network, "Couldn't reach TONE3000. Check your internet connection.");
        return;
    }
    if (tokenResponse.status < 200 || tokenResponse.status >= 300)
    {
        fail(ErrorKind::Auth, "TONE3000 rejected the sign-in. Please try again.");
        return;
    }

    JsonValue tokenJson;
    if (!parseJsonDocument(tokenResponse.body, tokenJson))
    {
        fail(ErrorKind::Response, "TONE3000 returned an unexpected sign-in answer.");
        return;
    }

    tokens.access = tokenJson.stringField("access_token");
    tokens.refresh = tokenJson.stringField("refresh_token");
    tokens.expiresAt = nowSeconds() + static_cast<long long>(tokenJson.numberField("expires_in", 3600.0));
    if (tokens.access.empty())
    {
        fail(ErrorKind::Response, "TONE3000 returned an unexpected sign-in answer.");
        return;
    }

    // The account name is a nicety for the dialog ("Signed in as @x"); a
    // failure here must not sink a sign-in that otherwise worked.
    {
        JsonValue user;
        std::string ignoredError;
        ErrorKind ignoredKind = ErrorKind::None;
        if (apiGet("/api/v1/user", tokens, user, ignoredError, ignoredKind, "getUser"))
        {
            const std::string username = user.stringField("username");
            tokens.account = username.empty() ? std::string() : ("@" + username);
        }
        tokens.onboarded = true;
        writeStoredTokens(tokens);
    }

    publish([&tokens](Snapshot& s) {
        s.signedIn = true;
        s.account = tokens.account;
        s.onboarded = true;
    });

    if (cancelFlag.load())
    {
        resetToIdle("Cancelled. Nothing was changed.");
        return;
    }

    if (toneId <= 0)
    {
        fail(ErrorKind::Callback,
             "TONE3000 came back without a tone. Nothing was downloaded - try again.");
        return;
    }

    // ---- tone + models
    setStatus(Phase::LoadingTone, "Fetching the tone from TONE3000...");

    JsonValue toneJson;
    std::string apiError;
    ErrorKind apiErrorKind = ErrorKind::None;
    if (!apiGet("/api/v1/tones/" + std::to_string(toneId), tokens, toneJson, apiError, apiErrorKind, "getTone"))
    {
        fail(apiErrorKind, apiError);
        return;
    }

    ToneDetails tone = parseTone(toneJson);

    JsonValue modelsJson;
    if (!apiGet("/api/v1/models?tone_id=" + std::to_string(toneId) + "&page=1&page_size=50",
                tokens, modelsJson, apiError, apiErrorKind, "listModels"))
    {
        fail(apiErrorKind, apiError);
        return;
    }

    std::vector<ModelEntry> models = parseModels(modelsJson, false);
    if (models.empty())
        models = parseModels(toneJson, false);

    if (models.empty())
    {
        fail(ErrorKind::Response, "That tone doesn't have a downloadable model of this kind.");
        return;
    }

    // Keep only the files the target slot can actually use. TONE3000 serves
    // IRs as .wav and NAM models as .nam; a mismatch here means the catalog
    // filter and the payload disagree, and loading it would fail later with a
    // much worse message. Only prune when something actually matches though:
    // a payload whose URLs all lack a recognizable extension is better handed
    // to the file validator than rejected before a download is even tried.
    const auto matchesSlot = [kind](const ModelEntry& model) {
        return (kind == AssetKind::Nam) ? urlPathEndsWith(model.url, ".nam")
                                        : urlPathEndsWith(model.url, ".wav");
    };
    if (std::any_of(models.begin(), models.end(), matchesSlot))
    {
        models.erase(std::remove_if(models.begin(), models.end(),
                                    [&matchesSlot](const ModelEntry& model) { return !matchesSlot(model); }),
                     models.end());
    }

    if (models.empty())
    {
        fail(ErrorKind::Response,
             kind == AssetKind::Nam
                 ? "That tone has no NAM models to download. Pick a NAM tone instead."
                 : "That tone has no IR files to download. Pick a cabinet/IR tone instead.");
        return;
    }

    tone.models = models;

    publish([&tone](Snapshot& s) {
        s.tone = tone;
        s.chosenModel = (tone.models.size() == 1) ? 0 : -1;
    });

    int index = 0;
    if (models.size() > 1)
    {
        setStatus(Phase::ChoosingModel, "This tone has more than one model - choose one.");
        index = waitForChoice(kModelChoiceTimeoutSeconds);
        if (index == -1)
        {
            resetToIdle("Cancelled. Nothing was changed.");
            return;
        }
        if (index == -2)
        {
            fail(ErrorKind::Timeout, "No model was chosen - try again.");
            return;
        }
        if (index < 0 || index >= static_cast<int>(models.size()))
            index = 0;
    }

    const ModelEntry& model = models[static_cast<std::size_t>(index)];
    publish([index, &model](Snapshot& s) {
        s.chosenModel = index;
        s.phase = Phase::Downloading;
        s.status = model.name.empty() ? "Downloading the model..." : ("Downloading " + model.name + "...");
    });
    downloadProgress.store(0);

    // ---- download
    const std::string extension = (kind == AssetKind::Nam) ? ".nam" : ".wav";
    std::string baseName = model.name;
    if (baseName.empty())
        baseName = tone.title;
    if (baseName.empty())
        baseName = "tone3000-model";
    baseName = sanitizeFilename(baseName);
    // uniquePath() appends the extension itself, so an API name that already
    // ends in ".nam"/".wav" must not turn into "Model.nam.nam".
    if (endsWithNoCase(baseName, extension))
        baseName.resize(baseName.size() - extension.size());
    if (baseName.empty())
        baseName = "model";

    const std::string targetPath = uniquePath(Client::libraryDir(kind), baseName, extension);
    const std::string partialPath = targetPath + ".part";

    const bool needsToken = isTone3000ApiUrl(model.url);
    std::string downloadError;
    const bool downloaded = httpDownloadFile(model.url, needsToken ? tokens.access : std::string(),
                                             partialPath, &downloadProgress, downloadError);

    if (cancelFlag.load())
    {
        std::error_code ec;
        std::filesystem::remove(partialPath, ec);
        resetToIdle("Cancelled. Nothing was changed.");
        return;
    }

    if (!downloaded)
    {
        std::error_code ec;
        std::filesystem::remove(partialPath, ec);
        if (downloadError == "http_401" || downloadError == "http_403")
            fail(ErrorKind::Download, "TONE3000 refused the download. Try signing in again.");
        else if (startsWith(downloadError, "http_"))
            fail(ErrorKind::Download, "The download failed (HTTP " + downloadError.substr(5) + "). Try again.");
        else
            fail(ErrorKind::Download, "The download didn't finish. Check your connection and try again.");
        return;
    }

    // ---- validate before it reaches a slot
    const bool valid = (kind == AssetKind::Nam) ? looksLikeNamHeader(partialPath)
                                                : looksLikeWavHeader(partialPath);
    if (!valid)
    {
        std::error_code ec;
        std::filesystem::remove(partialPath, ec);
        fail(ErrorKind::InvalidFile,
             kind == AssetKind::Nam
                 ? "That file doesn't look like a NAM model. Nothing was changed."
                 : "That file doesn't look like an IR WAV. Nothing was changed.");
        return;
    }

    std::error_code renameEc;
    std::filesystem::rename(partialPath, targetPath, renameEc);
    if (renameEc)
    {
        // Cross-device or a locked file: fall back to a copy, then drop the
        // partial. Both are in the same folder in practice, but Windows can
        // still refuse a rename while a virus scanner has it open.
        std::error_code copyEc;
        std::filesystem::copy_file(partialPath, targetPath, std::filesystem::copy_options::overwrite_existing, copyEc);
        std::filesystem::remove(partialPath, renameEc);
        if (copyEc)
        {
            fail(ErrorKind::Disk, "Couldn't save the file into the library. Check that the folder is writable.");
            return;
        }
    }

    writeSidecar(targetPath, tone, model);

    publish([targetPath, index](Snapshot& s) {
        s.phase = Phase::Done;
        s.savedPath = targetPath;
        s.chosenModel = index;
        s.downloadedBytes = 0;
        s.status = (s.kind == AssetKind::Nam) ? "Loaded into the NAM slot." : "Loaded into the Cabinet slot.";
    });
}

// -------------------------------------------------------------- public API

Client::Client()
    : impl(std::make_shared<Impl>())
{
}

Client::~Client()
{
    cancel();
}

void Client::begin(AssetKind kind)
{
    if (impl->running.load())
        return;

    if (impl->worker.joinable())
        impl->worker.join();

    impl->cancelFlag.store(false);
    {
        std::lock_guard<std::mutex> lock(impl->choiceMutex);
        impl->choiceMade = false;
        impl->chosenIndex = -1;
    }

    impl->running.store(true);
    std::shared_ptr<Impl> self = impl;
    impl->worker = std::thread([self, kind] { self->run(kind); });
}

void Client::cancel()
{
    impl->cancelFlag.store(true);
    {
        std::lock_guard<std::mutex> lock(impl->choiceMutex);
        impl->choiceCv.notify_all();
    }

    // A download already inside curl cannot be interrupted (its own
    // --max-time bounds it), so say so instead of leaving the dialog on
    // "Downloading..." with a spinning bar for up to two minutes.
    impl->publish([](Snapshot& s) {
        switch (s.phase)
        {
        case Phase::Starting:
        case Phase::WaitingForBrowser:
        case Phase::LoadingTone:
        case Phase::ChoosingModel:
        case Phase::Downloading:
            s.status = "Cancelling...";
            break;
        default:
            break;
        }
    });
}

void Client::reopenBrowser()
{
    const std::string url = snapshot().authorizeUrl;
    if (!url.empty())
        openUrl(url);
}

void Client::chooseModel(int index)
{
    {
        std::lock_guard<std::mutex> lock(impl->choiceMutex);
        impl->chosenIndex = index;
        impl->choiceMade = true;
    }
    impl->choiceCv.notify_all();
}

void Client::signOut()
{
    clearStoredTokens();
    impl->publish([](Snapshot& s) {
        s.signedIn = false;
        s.account.clear();
    });
}

bool Client::busy() const
{
    return impl->running.load();
}

Snapshot Client::snapshot() const
{
    std::lock_guard<std::mutex> lock(impl->mutex);
    Snapshot copy = impl->snapshot;
    copy.downloadedBytes = impl->downloadProgress.load();
    return copy;
}

void Client::loadStoredSession()
{
    const StoredTokens tokens = readStoredTokens();
    const bool signedIn = tokens.usable();
    impl->publish([signedIn, &tokens](Snapshot& s) {
        s.signedIn = signedIn;
        s.account = tokens.account;
        s.onboarded = tokens.onboarded;
    });
}

void Client::markOnboarded()
{
    StoredTokens tokens = readStoredTokens();
    if (tokens.onboarded)
        return;
    tokens.onboarded = true;
    writeStoredTokens(tokens);
    impl->publish([](Snapshot& s) { s.onboarded = true; });
}

} // namespace AmpForgeTone3000
