#pragma once

#include "parametric_eq_limits.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>

namespace lex480 {

struct EqSettings {
    unsigned frequency = 0, fine = 0, quality = 0, gain = 0;
    bool operator==(const EqSettings&) const = default;
};

struct EqCoefficients {
    unsigned frequency, adjustedFrequency;
    unsigned frequencyCompensation, extraCompensation;
    unsigned feedback, extraFeedback;
    unsigned gain, gainExtension;
    unsigned quality;
    bool cut;
};

class ParametricEqCurves {
public:
    explicit ParametricEqCurves(std::span<const std::uint8_t> hostRom) {
        std::copy_n(hostRom.begin() + tableBase - 0x20000, tables.size(), tables.begin());
    }

    EqCoefficients coefficients(EqSettings settings, bool highBand) const noexcept {
        const auto f = settings.frequency;
        const auto shelved = settings.quality == 0;
        const auto highShelf = highBand && shelved;
        const auto q = shelved ? 0 : settings.quality - 1;
        const auto cut = settings.gain < 24;
        const auto level = std::max(settings.gain, eqMinimumGain(f, settings.quality, highBand));
        const auto magnitude = level < 24 ? 24 - level : level - 24;
        auto gain = word(0x0a2a02, magnitude) * 256 / word(0x0a2a66, q);
        if (f >= 27) {
            // ROM uses (frequency correction / 32) raised to min(Q index, 5) / 4.
            const auto correction = std::pow(word(0x0a2a86, f - 27) / 32.0, std::min(q, 5u) / 4.0);
            gain = static_cast<unsigned>(gain * correction);
        }
        if (shelved)
            gain = highShelf && cut ? word(0x0a2a34, magnitude) : gain / 2;

        const auto clock = frequencyClock(f, q);
        const auto integerClock = std::min(clock, 255u);
        auto compensation = frequencyCompensation(f, integerClock);
        const auto adjustedClock = !highShelf && gain > 512 ?
            std::min(255u, integerClock * (gain / 2) / 256) : integerClock;
        const auto divisor = adjustedClock * 256 / integerClock;
        const auto frequency = integerClock * 256 + settings.fine * 16;
        auto adjustedFrequency = adjustedClock * 256 + settings.fine * divisor / 16;
        if (shelved) {
            if (highShelf) adjustedFrequency = 0xff00;
            else compensation = 0;
        }

        const auto [feedback, extraFeedback] = feedbackCoefficients(f, q);
        const auto scaledGain = gain * 256 / divisor;
        const auto extendGain = scaledGain > 1023;
        return {frequency, adjustedFrequency,
                std::min(compensation, 255u), compensation > 255 ? compensation - 255 : 0,
                std::min(feedback * 256 / divisor, 255u), std::min(extraFeedback * 256 / divisor, 255u),
                (extendGain ? scaledGain / 2 : scaledGain) * 128, extendGain ? 0xff00u : 0,
                q, cut};
    }

private:
    static constexpr unsigned tableBase = 0x0a2960;
    std::array<std::uint8_t, 0x0a2ab8 - tableBase> tables{};

    unsigned word(unsigned address, unsigned index) const noexcept {
        const auto offset = address - tableBase + 2 * index;
        return unsigned{tables[offset]} * 256 + tables[offset + 1];
    }

    unsigned frequencyClock(unsigned frequency, unsigned quality) const noexcept {
        const auto trim = std::min(quality, 3u);
        if (frequency < 12) return frequency + 1;
        if (frequency < 24) return 12 + 2 * (frequency - 11);
        if (frequency < 30) return 36 + 4 * (frequency - 23);
        if (frequency < 36) return 36 + 4 * (frequency - 23) + word(0x0a2960, frequency - 30) * trim / 3;
        if (frequency < 46) return 84 + 8 * (frequency - 35) + word(0x0a2960, frequency - 30) * trim / 3;
        if (frequency == 51) return 220;
        constexpr std::array<unsigned, 5> clocks{172, 180, 188, 196, 208};
        constexpr std::array<unsigned, 5> trims{48, 40, 32, 24, 12};
        const auto i = frequency - 46;
        return clocks[i] + trims[i] * trim / 3;
    }

    unsigned frequencyCompensation(unsigned frequency, unsigned clock) const noexcept {
        if (clock > 60) return word(0x0a2982, (clock - 60) / 4);
        if (frequency == 0) return 0;
        if (frequency < 12) return frequency - 1;
        if (frequency < 24) return frequency - 2;
        if (frequency < 30) return word(0x0a29d6, frequency - 24);
        return 0;
    }

    std::array<unsigned, 2> feedbackCoefficients(unsigned frequency, unsigned q) const noexcept {
        auto feedback = word(0x0a29e2, q);
        if (frequency < 39) return {feedback, 0};
        if (frequency <= 40) return {feedback + (q > 4 ? 20 : 0), 0};
        if (frequency <= 42) return {feedback + (q > 4 ? 25 : 0), 0};
        if (frequency <= 45) return {feedback + (q > 2 ? 30 : 0), 0};
        if (frequency == 46 || frequency == 47) {
            feedback += q > 2 ? 30 : 0;
            return {feedback, (frequency == 46 ? feedback : 2 * feedback) / 5};
        }
        if (frequency == 48) {
            if (q > 2) feedback = feedback * 3 / 4 + 30;
            return {feedback, feedback * 2 / 3};
        }
        if (frequency == 49) {
            if (q > 2) feedback = feedback * 4 / 5 + 30;
            return {feedback * 3 / 4, feedback * 2 / 3};
        }
        feedback = feedback * 3 / 4;
        return {frequency == 50 ? feedback : 0, feedback};
    }
};

} // namespace lex480
