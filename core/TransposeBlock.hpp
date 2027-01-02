#pragma once
#include "AudioBlock.hpp"
#include "Denormal.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <vector>

/*
 * TransposeBlock - moves the whole guitar up or down by a few semitones,
 * chords included, e.g. to play an Eb song on a guitar tuned to E.
 *
 * A read head follows the input at a slightly different speed, which
 * changes the pitch, so its distance to the input slowly drifts. Before it
 * gets too far (or too close) it jumps back. HarmonizerBlock does that on a
 * fixed clock, which makes chords warble; here the jump waits for a moment
 * when the sound on both sides matches, and lands exactly there. For a shift
 * of one semitone that is only a few jumps per second.
 *
 * The delay moves between about 1 and 24 ms.
 */

namespace ampforge {

class TransposeBlock : public AudioBlock
{
public:
    void setSampleRate(double sr) override
    {
        rate = sr;
        fadeLength = static_cast<int>(sr * 0.008);
        window = static_cast<int>(sr * 0.010);
        step = std::max(1, static_cast<int>(sr / 12000.0));
        searchEvery = std::max(1, static_cast<int>(sr * 0.001));
        smoothCoeff = 1.0f - static_cast<float>(std::exp(-2.0 * 3.14159265358979 * 2500.0 / sr));
        reset();
    }

    const char* getName() const override { return "Transpose"; }

    void setSemitones(float semitones)
    {
        ratio.store(std::pow(2.0f, std::clamp(std::round(semitones), -12.0f, 12.0f) / 12.0f),
                    std::memory_order_relaxed);
    }

    void reset() override
    {
        std::fill(buffer.begin(), buffer.end(), 0.0f);
        std::fill(smooth.begin(), smooth.end(), 0.0f);
        write = 0;
        smoothState = 0.0f;
        delay = kMinDelay;
        fadeLeft = 0;
        untilSearch = 0;
    }

    float processSample(float input) override
    {
        write = (write + 1) & mask;
        buffer[write] = input;
        smoothState = flushDenormal(smoothState + smoothCoeff * (input - smoothState));
        smooth[write] = smoothState;

        const double drift = 1.0 - static_cast<double>(ratio.load(std::memory_order_relaxed));
        if (drift == 0.0 && fadeLeft == 0)
        {
            if (delay == kMinDelay)
                return read(delay);
            oldDelay = delay; // back to 0 semitones: drop the extra delay
            delay = kMinDelay;
            match = 0.0f;
            fadeLeft = fadeLength;
        }

        delay = std::clamp(delay + drift, kMinDelay, static_cast<double>(mask) * 0.5);
        if (fadeLeft == 0 && --untilSearch <= 0)
        {
            untilSearch = searchEvery;
            maybeJump(drift);
        }
        if (fadeLeft == 0)
            return read(delay);

        oldDelay = std::clamp(oldDelay + drift, kMinDelay, static_cast<double>(mask) * 0.75);
        const float t = 1.0f - static_cast<float>(fadeLeft) / static_cast<float>(fadeLength);
        const float in = 0.5f - 0.5f * std::cos(3.14159265f * t);
        const float out = 1.0f - in;
        --fadeLeft;
        // Keeps the level steady however well the two sides match.
        const float level = std::sqrt(in * in + out * out + 2.0f * in * out * match);
        return (read(delay) * in + read(oldDelay) * out) / level;
    }

private:
    static constexpr double kMinDelay = 2.0; // samples the interpolation needs

    float at(const std::vector<float>& data, double back) const
    {
        return data[(write - static_cast<std::size_t>(back)) & mask];
    }

    float read(double back) const
    {
        const double whole = std::floor(back);
        const float f = static_cast<float>(back - whole);
        const float a = at(buffer, whole - 1.0), b = at(buffer, whole), c = at(buffer, whole + 1.0),
                    d = at(buffer, whole + 2.0);
        return b + 0.5f * f * (c - a + f * (2.0f * a - 5.0f * b + 4.0f * c - d + f * (3.0f * (b - c) + d - a)));
    }

    // How alike (-1..1) the last `window` samples are at two delays.
    float similarity(double first, double second) const
    {
        float cross = 0.0f, e1 = 1e-9f, e2 = 1e-9f;
        const std::size_t p = write - static_cast<std::size_t>(first), q = write - static_cast<std::size_t>(second);
        for (int i = 0; i < window; i += step)
        {
            const float x = smooth[(p - static_cast<std::size_t>(i)) & mask];
            const float y = smooth[(q - static_cast<std::size_t>(i)) & mask];
            cross += x * y;
            e1 += x * x;
            e2 += y * y;
        }
        return cross / std::sqrt(e1 * e2);
    }

    void maybeJump(double drift)
    {
        const double ms = rate * 0.001;
        const double fadeDrift = std::abs(drift) * fadeLength;
        const double low = kMinDelay + (drift < 0.0 ? fadeDrift : 0.0);
        const double high = 24.0 * ms;
        // 0 = may jump if the match is excellent, 1 = has to jump now.
        const double spare = drift > 0.0 ? high - delay : delay - low;
        const double patience = 10.0 * ms;
        if (spare > patience)
            return;
        const double urgency = std::clamp(1.0 - (spare - std::abs(drift) * searchEvery) / (patience * 0.9), 0.0, 1.0);

        const double room = drift > 0.0 ? delay - low : high - delay;
        const double sign = drift > 0.0 ? -1.0 : 1.0;
        double best = 0.0;
        float bestMatch = -2.0f;
        for (double lag = 3.0 * ms; lag <= room; lag += step)
        {
            const float m = similarity(delay, delay + sign * lag);
            if (m > bestMatch) { bestMatch = m; best = lag; }
        }
        if (best == 0.0)
            return;
        const double centre = best;
        for (double lag = centre - step + 1; lag < centre + step && lag <= room; lag += 1.0)
        {
            const float m = similarity(delay, delay + sign * lag);
            if (m > bestMatch) { bestMatch = m; best = lag; }
        }
        if (bestMatch < 0.995f - 0.5f * static_cast<float>(urgency * urgency) && urgency < 1.0)
            return;

        oldDelay = delay;
        delay += sign * best;
        match = std::clamp(bestMatch, 0.0f, 1.0f);
        fadeLeft = fadeLength;
    }

    double rate = 44100.0;
    std::atomic<float> ratio{1.0f};
    // Input, and a low-passed copy to compare. Sized once, for any sample
    // rate, so changing the rate never reallocates under the audio thread.
    static constexpr std::size_t kBufferSize = 32768;
    static constexpr std::size_t mask = kBufferSize - 1;
    std::vector<float> buffer = std::vector<float>(kBufferSize, 0.0f);
    std::vector<float> smooth = std::vector<float>(kBufferSize, 0.0f);
    std::size_t write = 0;
    float smoothCoeff = 1.0f, smoothState = 0.0f;
    double delay = kMinDelay, oldDelay = kMinDelay;
    float match = 0.0f;
    int fadeLength = 1, fadeLeft = 0, window = 1, step = 1, searchEvery = 1, untilSearch = 0;
};

} // namespace ampforge
