// Tests for the NAM loudness correction (core/NamLoudness.hpp).

#include "test_harness.hpp"

#include "NamLoudness.hpp"

#include <limits>

using namespace ampforge;

AMPFORGE_TEST(namloudness_brings_captures_to_the_same_level)
{
    for (const double loudness : {-12.1, -18.0, -22.3, -27.1})
        CHECK_NEAR(loudness + 20.0 * std::log10(namLoudnessGain(loudness)), kNamTestOutputDb, 1e-4);
}

AMPFORGE_TEST(namloudness_limits_extreme_measurements)
{
    CHECK_NEAR(namLoudnessGain(std::numeric_limits<double>::quiet_NaN()), 1.0f, 1e-6);
    CHECK_NEAR(namLoudnessGain(-200.0), 10.0f, 1e-4);
    CHECK_NEAR(namLoudnessGain(100.0), 0.1f, 1e-5);
}

AMPFORGE_TEST(namloudness_test_signal_has_the_same_level_at_any_sample_rate)
{
    for (const double rate : {44100.0, 48000.0, 96000.0})
    {
        const std::vector<float> signal = namTestSignal(rate);
        CHECK_NEAR(static_cast<double>(signal.size()), rate * 2.0, 1.0);
        CHECK_NEAR(rmsDb(signal), kNamTestInputDb, 1e-3);
    }
}
