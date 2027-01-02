#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ampforge {

// NAM captures come out at very different levels, and many .nam files don't
// say how loud they are. So each capture is measured when it loads: a short
// synthetic guitar part goes through it, and the gain that brings the result
// to a common level is used while "Normalize" is on.
//
// The part is played at the level of a real guitar input, not near full
// scale. That matters: a clean amp gets quieter with its input and a
// distorted one hardly does, so a hot test signal would leave clean captures
// far too quiet next to distorted ones.
constexpr double kNamTestInputDb = -33.0;  // RMS
constexpr double kNamTestOutputDb = -22.0; // RMS every capture is brought to
constexpr double kNamMaxLoudnessCorrectionDb = 20.0;

inline float namLoudnessGain(double measuredDb)
{
    if (!std::isfinite(measuredDb))
        return 1.0f;
    const double db = std::clamp(kNamTestOutputDb - measuredDb,
                                 -kNamMaxLoudnessCorrectionDb, kNamMaxLoudnessCorrectionDb);
    return static_cast<float>(std::pow(10.0, db / 20.0));
}

inline double rmsDb(const std::vector<float>& samples)
{
    double energy = 0.0;
    for (const float s : samples)
        energy += static_cast<double>(s) * s;
    return 10.0 * std::log10(energy / static_cast<double>(std::max<std::size_t>(samples.size(), 1)));
}

// Two seconds of plucked strings (Karplus-Strong): two chords, then single
// notes going up. Always the same for a given sample rate.
inline std::vector<float> namTestSignal(double sampleRate)
{
    struct Note { double start, length, freq; };
    static constexpr Note kNotes[] = {
        { 0.0, 0.5, 82.41 },   { 0.0, 0.5, 123.47 },  { 0.0, 0.5, 164.81 },
        { 0.5, 0.5, 110.0 },   { 0.5, 0.5, 164.81 },  { 0.5, 0.5, 220.0 },
        { 1.0, 0.25, 196.0 },  { 1.25, 0.25, 293.66 },
        { 1.5, 0.25, 392.0 },  { 1.75, 0.25, 587.33 },
    };

    std::vector<float> out(static_cast<std::size_t>(sampleRate * 2.0), 0.0f);
    std::uint32_t seed = 1;
    for (const Note& note : kNotes)
    {
        std::vector<float> string(static_cast<std::size_t>(sampleRate / note.freq + 0.5));
        float smooth = 0.0f, mean = 0.0f;
        for (float& s : string)
        {
            seed = seed * 1664525u + 1013904223u;
            const float noise = static_cast<float>(seed >> 16) / 32768.0f - 1.0f;
            smooth += 0.35f * (noise - smooth);
            s = smooth;
            mean += s;
        }
        mean /= static_cast<float>(string.size());
        for (float& s : string)
            s -= mean;

        const std::size_t begin = static_cast<std::size_t>(note.start * sampleRate);
        const std::size_t end = std::min(out.size(), begin + static_cast<std::size_t>(note.length * sampleRate));
        std::size_t i = 0;
        for (std::size_t n = begin; n < end; ++n)
        {
            const std::size_t following = (i + 1) % string.size();
            out[n] += string[i];
            string[i] = 0.498f * (string[i] + string[following]);
            i = following;
        }
    }

    const float gain = static_cast<float>(std::pow(10.0, (kNamTestInputDb - rmsDb(out)) / 20.0));
    for (float& s : out)
        s *= gain;
    return out;
}

} // namespace ampforge
