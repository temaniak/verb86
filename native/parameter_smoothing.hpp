#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace lex480 {

constexpr unsigned controlRampFrames = 96;
constexpr int controlRampShift = 12;
constexpr int controlRampUnity = 1 << controlRampShift;
constexpr auto controlRamp = [] {
    std::array<int, controlRampFrames + 1> values{};
    constexpr std::int64_t length = controlRampFrames;
    constexpr auto denominator = length * length * length;
    for (std::int64_t t = 0; t <= length; ++t)
        values[t] = static_cast<int>((controlRampUnity * t * t * (3 * length - 2 * t) + denominator / 2) / denominator);
    return values;
}();

struct CoefficientRamp {
    static constexpr int fractionalBits = 8;
    static constexpr int unity = 1 << fractionalBits;
    std::uint64_t lastFrame = 0;
    unsigned form = 0;
    int target = 0, offset = 0;
    unsigned remaining = 0;
    unsigned envelopeStep = 1;

    // Unpack a complete signed multiplier before slewing it. Its encoded
    // digits can carry independently, and intermediate digit values can
    // describe a gain outside both endpoints.
    int process(int gain, unsigned shape, std::uint64_t frame, bool observe) noexcept {
        if (form != shape || frame != lastFrame + 1) {
            form = shape;
            target = gain;
            remaining = 0;
        }
        lastFrame = frame;
        int correction = static_cast<int>((static_cast<std::int64_t>(offset) * controlRamp[remaining]) >> controlRampShift);
        if (observe && gain != target) {
            const auto fullScale = std::int64_t{1} << (shape & 31);
            const auto difference = static_cast<std::int64_t>(std::abs(target - gain));
            if (remaining || difference * 256 >= fullScale) {
                offset = correction + (target - gain) * unity;
                // Give an already stepped firmware ramp a short interpolation
                // between writes so successive small changes do not build lag.
                envelopeStep = difference * 16 < fullScale ? 8 : 1;
                remaining = controlRampFrames;
                correction = offset;
            }
        }
        target = gain;
        if (remaining) remaining -= envelopeStep;
        return gain * unity + correction;
    }
};

template <std::size_t Timeline>
class ParameterEdits {
public:
    void beginCoefficients() noexcept { trackThrough = open; }

    void beginReset(std::uint64_t frame) noexcept {
        fadeOutGain = gainAt(frame);
        fadeFrom = frame;
        fadeBackAt = open;
        trackThrough = frame;
    }

    void finish(std::uint64_t frame) noexcept {
        if (trackThrough == open) trackThrough = frame + 2 * controlRampFrames;
        if (fadeBackAt == open) {
            fadeInGain = gainAt(frame);
            fadeBackAt = frame;
        }
    }

    bool observeCoefficients(std::uint64_t frame) const noexcept {
        return frame < trackThrough;
    }

    void capture(std::uint64_t frame) noexcept {
        if (observeCoefficients(frame)) tracked[frame % Timeline] = frame + 1;
    }

    bool wasTracking(std::uint64_t frame) const noexcept {
        return tracked[frame % Timeline] == frame + 1;
    }

    void applyResetEnvelope(std::uint64_t frame, std::int32_t* stereo) const noexcept {
        const int gain = gainAt(frame);
        if (gain == controlRampUnity) return;
        stereo[0] = (stereo[0] * gain) >> controlRampShift;
        stereo[1] = (stereo[1] * gain) >> controlRampShift;
    }

private:
    int gainAt(std::uint64_t frame) const noexcept {
        if (frame < fadeFrom) return controlRampUnity;
        if (frame < fadeBackAt) {
            const auto elapsed = std::min<std::uint64_t>(frame - fadeFrom, controlRampFrames);
            return (fadeOutGain * controlRamp[controlRampFrames - elapsed]) >> controlRampShift;
        }
        const auto elapsed = std::min<std::uint64_t>(frame - fadeBackAt, controlRampFrames);
        return fadeInGain + (((controlRampUnity - fadeInGain) * controlRamp[elapsed]) >> controlRampShift);
    }

    static constexpr auto open = UINT64_MAX;
    std::array<std::uint64_t, Timeline> tracked{};
    std::uint64_t trackThrough = 0;
    std::uint64_t fadeFrom = open, fadeBackAt = 0;
    int fadeOutGain = controlRampUnity, fadeInGain = 0;
};

} // namespace lex480
