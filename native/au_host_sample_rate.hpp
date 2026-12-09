#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <type_traits>
#include <utility>
#include <vector>

namespace lex480::au_rate {

inline constexpr unsigned engineRate = 48000;
inline constexpr unsigned maxFrames = 512;
using StereoFrame = std::array<float, 2>;

struct StereoInput {
    const float* left;
    const float* right;
    unsigned stride;
    StereoFrame operator[](unsigned i) const noexcept { return {left[i * stride], right[i * stride]}; }
};

struct StereoOutput {
    float* left;
    float* right;
    unsigned stride;
    void write(unsigned i, StereoFrame sample) const noexcept {
        left[i * stride] = sample[0];
        right[i * stride] = sample[1];
    }
};

struct MonoInput {
    const float* samples;
    std::array<float, 1> operator[](unsigned i) const noexcept { return {samples[i]}; }
};

struct MonoOutput {
    float* samples;
    void write(unsigned i, std::array<float, 1> sample) const noexcept { samples[i] = sample[0]; }
};

template<unsigned OutputChannels>
class SampleRateBridge {
    static_assert(OutputChannels == 1 || OutputChannels == 2);
    using OutputFrame = std::array<float, OutputChannels>;
    using OutputSource = std::conditional_t<OutputChannels == 1, MonoInput, StereoInput>;
    using OutputDestination = std::conditional_t<OutputChannels == 1, MonoOutput, StereoOutput>;
    // Both conversions use the same integer clock. Sessions at fractional
    // rates, such as 47.952 kHz pull-down, retain phase across render slices.
    static constexpr std::uint64_t ticksPerHz = 100000;
    static constexpr std::uint64_t hostPeriod = engineRate * ticksPerHz;
    static constexpr unsigned baseRadius = 48;

    static std::uint64_t ceilDivide(std::uint64_t value, std::uint64_t divisor) noexcept {
        return (value + divisor - 1) / divisor;
    }

    struct Timing {
        std::uint64_t enginePeriod = hostPeriod;
        std::uint64_t alignment = 0;
        unsigned inputRadius = 0, outputRadius = 0, chunk = maxFrames, latency = 1;

        explicit Timing(double rate = engineRate) noexcept {
            enginePeriod = static_cast<std::uint64_t>(std::llround(rate * ticksPerHz));
            if (enginePeriod == hostPeriod) return;
            inputRadius = static_cast<unsigned>(ceilDivide(baseRadius * std::max(enginePeriod, hostPeriod), hostPeriod));
            outputRadius = static_cast<unsigned>(ceilDivide(baseRadius * std::max(enginePeriod, hostPeriod), enginePeriod));
            chunk = static_cast<unsigned>(std::min<std::uint64_t>(maxFrames, maxFrames * enginePeriod / hostPeriod));
            // The input filter reads the interval ending at the latest host
            // sample. The output filter reads forward from the latest engine
            // sample. Include the engine's one-frame pipeline in the delay.
            const auto delay = (inputRadius - 1) * hostPeriod + (outputRadius + 1) * enginePeriod;
            latency = static_cast<unsigned>(ceilDivide(delay, hostPeriod));
            alignment = latency * hostPeriod - delay;
        }

        bool native() const noexcept { return enginePeriod == hostPeriod; }
    };

    template<unsigned Channels>
    class SincFilter {
        using Frame = std::array<float, Channels>;
        static constexpr unsigned phases = 256;
        unsigned taps = 0, write = 0, historySize = 0;
        std::vector<float> coefficients;
        std::vector<Frame> history;

    public:
        void prepare(unsigned radius, double ratio, unsigned lookback = 0) {
            taps = 2 * radius;
            historySize = taps + lookback;
            coefficients.resize((phases + 1) * taps);
            history.resize(2 * historySize);
            const double cutoff = 0.94 * std::min(1.0, ratio);
            for (unsigned phase = 0; phase <= phases; ++phase) {
                auto* kernel = coefficients.data() + phase * taps;
                const double fraction = static_cast<double>(phase) / phases;
                double sum = 0;
                for (unsigned i = 0; i < taps; ++i) {
                    const double distance = double(i) + 1 - radius - fraction;
                    const double angle = std::numbers::pi * distance / radius;
                    const double window = 0.42 + 0.5 * std::cos(angle) + 0.08 * std::cos(2 * angle);
                    const double x = std::numbers::pi * cutoff * distance;
                    const double sinc = x == 0 ? 1 : std::sin(x) / x;
                    kernel[i] = static_cast<float>(cutoff * sinc * window);
                    sum += kernel[i];
                }
                for (unsigned i = 0; i < taps; ++i) kernel[i] = static_cast<float>(kernel[i] / sum);
            }
        }

        void reset(Frame fill = {}) noexcept {
            std::fill(history.begin(), history.end(), fill);
            write = 0;
        }

        void push(Frame sample) noexcept {
            // Mirror the ring so a convolution always reads one span.
            history[write] = history[write + historySize] = sample;
            if (++write == historySize) write = 0;
        }

        Frame read(double fraction, unsigned lookback = 0) const noexcept {
            const double phase = fraction * phases;
            const unsigned index = std::min(static_cast<unsigned>(phase), phases - 1);
            const float blend = static_cast<float>(phase - index);
            const auto* kernel = coefficients.data() + index * taps;
            const auto* samples = history.data() + (write + historySize - taps - lookback);
            Frame result{};
            for (unsigned i = 0; i < taps; ++i) {
                const float weight = kernel[i] + blend * (kernel[taps + i] - kernel[i]);
                result[0] += samples[i][0] * weight;
                if constexpr (Channels == 2) result[1] += samples[i][1] * weight;
            }
            return result;
        }
    };

    Timing timing;
    SincFilter<2> inputFilter;
    SincFilter<OutputChannels> outputFilter;
    std::uint64_t nextEngineSample = hostPeriod;
    std::vector<StereoFrame> dry;
    unsigned dryWrite = 0;

public:
    static bool supports(double rate) noexcept {
        // Bound the conversion ratio and guarantee room for at least one
        // host sample in each engine slice.
        return std::isfinite(rate) && rate >= 8000.0 && rate <= 768000.0;
    }

    static unsigned latencyAt(double rate, unsigned engineDelay) noexcept {
        return latencyFor(Timing(rate), engineDelay);
    }
    static unsigned latencyFor(const Timing& t, unsigned engineDelay) noexcept {
        if (t.native()) return engineDelay;
        const auto delay = t.latency * hostPeriod - t.alignment + (engineDelay - 1) * t.enginePeriod;
        return static_cast<unsigned>(ceilDivide(delay, hostPeriod));
    }
    unsigned latency(unsigned engineDelay) const noexcept { return latencyFor(timing, engineDelay); }
    unsigned chunkSize() const noexcept { return timing.chunk; }

    void prepare(double rate) {
        const Timing next(rate);
        if (next.enginePeriod != timing.enginePeriod || dry.empty()) {
            SincFilter<2> nextInput;
            SincFilter<OutputChannels> nextOutput;
            if (!next.native()) {
                const double ratio = static_cast<double>(next.enginePeriod) / hostPeriod;
                nextInput.prepare(next.inputRadius, 1 / ratio);
                nextOutput.prepare(next.outputRadius, ratio,
                                   static_cast<unsigned>(ceilDivide(hostPeriod, next.enginePeriod)));
            }
            std::vector<StereoFrame> nextDry(1 + latencyFor(next, 2));
            inputFilter = std::move(nextInput);
            outputFilter = std::move(nextOutput);
            dry = std::move(nextDry);
            timing = next;
        }
        reset();
    }

    void reset() noexcept {
        inputFilter.reset();
        outputFilter.reset();
        nextEngineSample = hostPeriod;
        std::fill(dry.begin(), dry.end(), StereoFrame{});
        dryWrite = 0;
    }

    void primeOutput(OutputFrame initial) noexcept { outputFilter.reset(initial); }

    std::int64_t eventTime(unsigned hostOffset) const noexcept {
        if (timing.native()) return hostOffset;
        // Apply the edit when its host input reaches the engine's clock.
        const auto tick = (std::uint64_t{hostOffset} + timing.inputRadius) * hostPeriod;
        return static_cast<std::int64_t>(tick) - static_cast<std::int64_t>(nextEngineSample);
    }

    std::uint64_t eventFrame(std::int64_t time) const noexcept {
        if (time <= 0) return 0;
        return timing.native() ? static_cast<std::uint64_t>(time) : ceilDivide(time, timing.enginePeriod);
    }

    std::int64_t eventDuration(unsigned engineFrames) const noexcept {
        return timing.native() ? engineFrames : static_cast<std::int64_t>(engineFrames * timing.enginePeriod);
    }

    unsigned convertInput(StereoInput in, unsigned begin, unsigned count, StereoOutput dst) noexcept {
        if (timing.native()) {
            for (unsigned i = 0; i < count; ++i) {
                const auto sample = in[begin + i];
                dst.write(i, sample);
            }
            return count;
        }

        unsigned generated = 0;
        auto next = nextEngineSample;
        for (unsigned i = 0; i < count; ++i) {
            auto sample = in[begin + i];
            for (auto& channel : sample) if (!std::isfinite(channel)) channel = 0;
            inputFilter.push(sample);
            while (next <= hostPeriod) {
                const auto filtered = inputFilter.read(static_cast<double>(next) / hostPeriod);
                dst.write(generated, filtered);
                ++generated;
                next += timing.enginePeriod;
            }
            next -= hostPeriod;
        }
        return generated;
    }

    void convertOutput(OutputSource src, OutputDestination out, unsigned begin, unsigned count, unsigned engineDelay) noexcept {
        if (timing.native()) {
            for (unsigned i = 0; i < count; ++i) out.write(begin + i, src[i]);
            return;
        }

        const auto delay = timing.latency * hostPeriod - timing.alignment + (engineDelay - 1) * timing.enginePeriod;
        const auto alignment = latency(engineDelay) * hostPeriod - delay;
        unsigned consumed = 0;
        const double inversePeriod = 1.0 / timing.enginePeriod;
        for (unsigned i = 0; i < count; ++i) {
            while (nextEngineSample <= hostPeriod) {
                outputFilter.push(src[consumed]);
                ++consumed;
                nextEngineSample += timing.enginePeriod;
            }
            nextEngineSample -= hostPeriod;
            const auto phase = timing.enginePeriod - nextEngineSample;
            // Fractionally pad the output so the delay is an exact number
            // of host samples for both PDC and the dry path without a ROM.
            const auto lookback = phase < alignment ? ceilDivide(alignment - phase, timing.enginePeriod) : 0;
            const auto fraction = (phase + lookback * timing.enginePeriod - alignment) * inversePeriod;
            out.write(begin + i, outputFilter.read(fraction, static_cast<unsigned>(lookback)));
        }
    }

    StereoFrame delayedDry(StereoFrame in, unsigned delay) noexcept {
        const auto read = (dryWrite + dry.size() - delay) % dry.size();
        const auto saved = dry[read];
        dry[dryWrite] = in;
        if (++dryWrite == dry.size()) dryWrite = 0;
        return saved;
    }
};

using HostSampleRate = SampleRateBridge<2>;
using GainSampleRate = SampleRateBridge<1>;
} // namespace lex480::au_rate
