// Tests for the preset -> NAM/IR file list (PresetFiles.hpp).

#include "test_harness.hpp"

#include "PresetFiles.hpp"

#include <sstream>

using namespace AmpForgePresetFiles;

AMPFORGE_TEST(presetfiles_round_trip_with_home_relative_paths)
{
    FilesByPreset written;
    written["Solo"].nam = "/home/me/NAM/One lead.nam";
    written["Solo"].ir = "/opt/irs/4x12.wav";
    written["Clean"].nam = "/home/me/NAM/Twin.nam";

    std::ostringstream out;
    write(out, "/home/me", written);
    CHECK(out.str().find("NAM ~/NAM/One lead.nam\n") != std::string::npos);
    CHECK(out.str().find("IR /opt/irs/4x12.wav\n") != std::string::npos);

    // Reading on another machine resolves "~" to that machine's home.
    std::istringstream in(out.str());
    FilesByPreset read;
    CHECK(parse(in, "/Users/me", read));
    CHECK(read.size() == 2);
    CHECK(read["Solo"].nam == "/Users/me/NAM/One lead.nam");
    CHECK(read["Solo"].ir == "/opt/irs/4x12.wav");
    CHECK(read["Clean"].nam == "/Users/me/NAM/Twin.nam");
    CHECK(read["Clean"].ir.empty());
}

AMPFORGE_TEST(presetfiles_only_shortens_real_home_paths)
{
    CHECK(shortenHome("/home/me2/a.nam", "/home/me") == "/home/me2/a.nam");
    CHECK(shortenHome("/home/me/a.nam", "") == "/home/me/a.nam");
    CHECK(expandHome("~other/a.nam", "/home/me") == "~other/a.nam");
}

AMPFORGE_TEST(presetfiles_tolerates_crlf_unknown_lines_and_truncation)
{
    std::istringstream in("AMPFORGE-PRESET-FILES 1\r\nPRESET\r\nA\r\nNAM /a.nam\r\nFUTURE x\r\nENDPRESET\r\n"
                          "PRESET\nB\nNAM /b.nam\n");
    FilesByPreset read;
    CHECK(parse(in, "", read));
    CHECK(read.size() == 1);
    CHECK(read["A"].nam == "/a.nam");
}

AMPFORGE_TEST(presetfiles_refuses_newer_format)
{
    std::istringstream in("AMPFORGE-PRESET-FILES 2\nPRESET\nA\nNAM /a.nam\nENDPRESET\n");
    FilesByPreset read;
    CHECK(!parse(in, "", read));
    CHECK(read.empty());
}
