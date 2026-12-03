/*
 * Tests for the versioned preset file format (PresetFile.hpp).
 *
 * These cover the compatibility promises in docs/COMPATIBILITY.md - the
 * cases that would otherwise only be noticed after a user's presets were
 * already mangled: legacy header-less files, CRLF files exported on
 * Windows, files saved by an older build with fewer parameters, extra
 * values from a newer build, malformed numbers, truncated writes, and a
 * future format version this build must never overwrite.
 */

#include "test_harness.hpp"

#include "PresetFile.hpp"

#include <sstream>
#include <string>
#include <vector>

using namespace AmpForgePresetFile;

namespace {

// Small, readable parameter count - the format doesn't care that the real
// plugin has ~60 parameters.
constexpr uint32_t kTestParamCount = 3;
using TestEntry = Entry<kTestParamCount>;
using TestPresets = std::vector<TestEntry>;

const float kTestDefaults[kTestParamCount] = {1.0f, 2.0f, 3.0f};

TestPresets parseText(const std::string& text, ParseResult* result = nullptr)
{
    std::istringstream in(text);
    TestPresets presets;
    const ParseResult r = parse(in, kTestDefaults, presets);
    if (result != nullptr)
        *result = r;
    return presets;
}

TestEntry makeEntry(const std::string& name, float a, float b, float c)
{
    TestEntry e;
    e.name = name;
    e.values[0] = a;
    e.values[1] = b;
    e.values[2] = c;
    return e;
}

} // namespace

AMPFORGE_TEST(presetfile_round_trip)
{
    const TestPresets written = {makeEntry("Clean", 0.1f, 0.2f, 0.3f),
                                 makeEntry("Dirty", -1.5f, 4.0f, 0.0f)};

    std::ostringstream out;
    write(out, written);

    // The current format announces its version up front.
    CHECK(out.str().rfind(std::string(kHeader) + " " + std::to_string(kFormatVersion), 0) == 0);

    const TestPresets read = parseText(out.str());
    CHECK(read.size() == written.size());
    if (read.size() == written.size())
    {
        for (std::size_t i = 0; i < read.size(); ++i)
        {
            CHECK(read[i].name == written[i].name);
            for (uint32_t j = 0; j < kTestParamCount; ++j)
                CHECK_NEAR(read[i].values[j], written[i].values[j], 1e-6);
        }
    }
}

AMPFORGE_TEST(presetfile_legacy_headerless_file)
{
    // Exactly what every build before 0.6 wrote: no header at all.
    const std::string legacy =
        "PRESET\n"
        "Old Preset\n"
        "0.500000\n"
        "1.500000\n"
        "2.500000\n"
        "ENDPRESET\n";

    ParseResult result = ParseResult::NewerFormat;
    const TestPresets read = parseText(legacy, &result);

    CHECK(result == ParseResult::Ok);
    CHECK(read.size() == 1);
    if (!read.empty())
    {
        CHECK(read[0].name == "Old Preset");
        CHECK_NEAR(read[0].values[0], 0.5, 1e-6);
        CHECK_NEAR(read[0].values[1], 1.5, 1e-6);
        CHECK_NEAR(read[0].values[2], 2.5, 1e-6);
    }
}

AMPFORGE_TEST(presetfile_crlf_file)
{
    // A preset exported on Windows and imported on Linux/macOS keeps bare
    // CRs. The name must stay clean and ENDPRESET must still match, or
    // everything after the first preset was silently dropped.
    const std::string crlf =
        "AMPFORGE-PRESETS 2\r\n"
        "PRESET\r\n"
        "Windows Preset\r\n"
        "0.100000\r\n"
        "0.200000\r\n"
        "0.300000\r\n"
        "ENDPRESET\r\n"
        "PRESET\r\n"
        "Second\r\n"
        "0.400000\r\n"
        "0.500000\r\n"
        "0.600000\r\n"
        "ENDPRESET\r\n";

    const TestPresets read = parseText(crlf);
    CHECK(read.size() == 2);
    if (read.size() == 2)
    {
        CHECK(read[0].name == "Windows Preset");
        CHECK(read[1].name == "Second");
        CHECK_NEAR(read[1].values[2], 0.6, 1e-6);
    }
}

AMPFORGE_TEST(presetfile_short_value_list_uses_defaults)
{
    // Written by an older build before a parameter was appended: only the
    // first value is present, the rest must come from the blank defaults
    // rather than staying zero.
    const std::string shorter =
        "PRESET\n"
        "Short\n"
        "9.000000\n"
        "ENDPRESET\n";

    const TestPresets read = parseText(shorter);
    CHECK(read.size() == 1);
    if (!read.empty())
    {
        CHECK_NEAR(read[0].values[0], 9.0, 1e-6);
        CHECK_NEAR(read[0].values[1], kTestDefaults[1], 1e-6);
        CHECK_NEAR(read[0].values[2], kTestDefaults[2], 1e-6);
    }
}

AMPFORGE_TEST(presetfile_extra_values_are_ignored)
{
    // Written by a newer build with more parameters: the extras must be
    // skipped without desyncing the next preset in the file.
    const std::string longer =
        "PRESET\n"
        "Future\n"
        "1.000000\n"
        "2.000000\n"
        "3.000000\n"
        "4.000000\n"
        "5.000000\n"
        "ENDPRESET\n"
        "PRESET\n"
        "After\n"
        "6.000000\n"
        "7.000000\n"
        "8.000000\n"
        "ENDPRESET\n";

    const TestPresets read = parseText(longer);
    CHECK(read.size() == 2);
    if (read.size() == 2)
    {
        CHECK(read[0].name == "Future");
        CHECK_NEAR(read[0].values[0], 1.0, 1e-6);
        CHECK_NEAR(read[0].values[2], 3.0, 1e-6);
        CHECK(read[1].name == "After");
        CHECK_NEAR(read[1].values[2], 8.0, 1e-6);
    }
}

AMPFORGE_TEST(presetfile_truncated_block_is_discarded)
{
    // A crash mid-save leaves a PRESET block with no ENDPRESET. It must
    // not become a bogus preset; the intact block before it survives.
    const std::string text =
        "PRESET\n"
        "Complete\n"
        "1.000000\n"
        "2.000000\n"
        "3.000000\n"
        "ENDPRESET\n"
        "PRESET\n"
        "Truncated\n"
        "4.000000\n";

    const TestPresets read = parseText(text);
    CHECK(read.size() == 1);
    if (!read.empty())
        CHECK(read[0].name == "Complete");
}

AMPFORGE_TEST(presetfile_malformed_value_falls_back_to_default)
{
    // A blank/garbled/non-finite value must not become 0 or NaN - it falls
    // back to that slot's blank default so the UI can't be poisoned.
    const std::string text =
        "PRESET\n"
        "Broken\n"
        "\n"
        "not-a-number\n"
        "nan\n"
        "ENDPRESET\n";

    const TestPresets read = parseText(text);
    CHECK(read.size() == 1);
    if (!read.empty())
    {
        CHECK_NEAR(read[0].values[0], kTestDefaults[0], 1e-6);
        CHECK_NEAR(read[0].values[1], kTestDefaults[1], 1e-6);
        CHECK_NEAR(read[0].values[2], kTestDefaults[2], 1e-6);
    }
}

AMPFORGE_TEST(presetfile_newer_version_is_not_parsed)
{
    // A future format this build doesn't understand is reported instead of
    // guessed at, so the caller can leave the file read-only rather than
    // save an older grammar back over it.
    const std::string text =
        "AMPFORGE-PRESETS 999\n"
        "PRESET\n"
        "From The Future\n"
        "1.000000\n"
        "2.000000\n"
        "3.000000\n"
        "ENDPRESET\n";

    ParseResult result = ParseResult::Ok;
    const TestPresets read = parseText(text, &result);

    CHECK(result == ParseResult::NewerFormat);
    CHECK(read.empty());
}

AMPFORGE_TEST(presetfile_malformed_header_is_ignored)
{
    // A header line with no usable version is skipped, and the file is
    // read as if it were a normal (legacy) file.
    const std::string text =
        "AMPFORGE-PRESETS\n"
        "PRESET\n"
        "Still Readable\n"
        "1.000000\n"
        "2.000000\n"
        "3.000000\n"
        "ENDPRESET\n";

    ParseResult result = ParseResult::NewerFormat;
    const TestPresets read = parseText(text, &result);

    CHECK(result == ParseResult::Ok);
    CHECK(read.size() == 1);
    if (!read.empty())
        CHECK(read[0].name == "Still Readable");
}
