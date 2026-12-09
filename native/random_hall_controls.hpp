#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <span>

namespace lex480 {

class RandomHallControls {
public:
    using Words = std::array<std::uint16_t, 25>;

    explicit RandomHallControls(std::span<const std::uint8_t> hostRom) {
        const auto byte = [&](unsigned address) { return hostRom[address - 0x20000]; };
        const auto word = [&](unsigned address) {
            return static_cast<std::uint16_t>(unsigned{byte(address)} * 256 + byte(address + 1));
        };
        const auto gain = [&](unsigned address) {
            return GainRoute{byte(address), byte(address + 1), byte(address + 2), byte(address + 3)};
        };
        const auto filter = [&](unsigned address) {
            return FilterRoute{gain(address), byte(address + 5), byte(address + 6)};
        };

        for (unsigned index = 0; index < mixRoutes.size(); ++index)
            mixRoutes[index] = gain(0x0a4de8 + 4 * index);
        for (unsigned index = 0; index < midRoutes.size(); ++index)
            midRoutes[index] = gain(0x0a4e00 + 4 * index);
        for (unsigned index = 0; index < bassRoutes.size(); ++index)
            bassRoutes[index] = gain(0x0a4e1a + 4 * index);
        for (unsigned index = 0; index < shapeRoutes.size(); ++index)
            shapeRoutes[index] = gain(0x0a4e6c + 4 * index);
        for (unsigned index = 0; index < tapRoutes.size(); ++index) {
            const auto address = 0x0a4e2e + 6 * index;
            tapRoutes[index] = {byte(address), byte(address + 1), word(address + 2), word(address + 4)};
        }
        spreadBias = word(0x0a4e26);
        for (unsigned index = 0; index < echoRoutes.size(); ++index) {
            const auto address = 0x0a4e94 + 10 * index;
            echoRoutes[index] = {gain(address + 6), word(address + 2), byte(address + 4)};
        }
        for (unsigned index = 0; index < echoLevels.size(); ++index)
            echoLevels[index] = byte(0x0a6cd0 + index);
        for (unsigned index = 0; index < rtHfRoutes.size(); ++index)
            rtHfRoutes[index] = filter(0x0a4ebe + 8 * index);
        for (unsigned index = 0; index < cutoffRoutes.size(); ++index) {
            cutoffRoutes[index] = filter(0x0a4ee0 + 8 * index);
            crossoverRoutes[index] = filter(0x0a4f02 + 8 * index);
        }
        for (unsigned index = 0; index < diffusionRoutes.size(); ++index) {
            const auto address = 0x0a4f24 + 10 * index;
            diffusionRoutes[index] = {{gain(address), byte(address + 7), byte(address + 8)},
                                      byte(address + 4), byte(address + 5)};
        }
        for (unsigned index = 0; index < spinRoutes.size(); ++index) {
            const auto address = 0x0a4f56 + 8 * index;
            spinRoutes[index] = {gain(address), gain(address + 4)};
        }
        for (unsigned index = 0; index < internalRoutes.size(); ++index)
            internalRoutes[index] = gain(0x0a4fa0 + 4 * index);
        for (unsigned index = 0; index < levelRoutes.size(); ++index) {
            levelRoutes[index] = gain(0x0a4fc2 + 4 * index);
            shelfRoutes[index] = gain(0x0a4fe4 + 4 * index);
        }
        for (unsigned index = 0; index < decayTimes.size(); ++index)
            decayTimes[index] = word(0x0a6d9a + 2 * index);
        for (unsigned index = 0; index < bassFactors.size(); ++index)
            bassFactors[index] = byte(0x0a6e1a + index);
        for (unsigned index = 0; index < mixCurves[0].size(); ++index) {
            mixCurves[0][index] = word(0x0a6c7c + 2 * index);
            mixCurves[1][index] = word(0x0a6c6a + 2 * index);
            for (unsigned shape = 0; shape < shapeCurves.size(); ++shape)
                shapeCurves[shape][index] = word(0x0a6a2a + 18 * shape + 2 * index);
        }
    }

    // Callback takes processor, opcode, first byte of mailbox payload, and bytes.
    // The effect's asynchronous Infinite phase is scheduled outside this class.
    template <class Append>
    void append(unsigned parameter, std::span<const std::uint16_t, 25> words, bool startup,
                Append&& appendZ80) const {
        if (parameter >= limits.size()) return;
        Words value;
        for (unsigned index = 0; index < limits.size(); ++index)
            value[index] = position(words[index], limits[index]);
        const bool infinite = value[2] == 64;

        if (parameter >= 7 && parameter <= 14) {
            const auto& echo = echoRoutes[(parameter - 7) / 2];
            if (parameter % 2 == 0) {
                appendGain(echo.gain, startup ? 0x0a : 0x09,
                           unsigned{echoLevels[value[parameter]]} << 8, appendZ80);
            } else {
                const auto samples = 96u * value[parameter];
                if (startup) emit(appendZ80, echo.gain.processor, 0x37, 1,
                                  {echo.gain.slot, hi(echo.base), lo(echo.base), hi(samples), lo(samples)});
                else emit(appendZ80, echo.gain.processor, 0x38, 1,
                          {echo.gain.slot, hi(echo.base), lo(echo.base), hi(samples), lo(samples), echo.fade});
            }
            return;
        }

        switch (parameter) {
        case 0:
            break; // Board loader issues Size/control init and reapplies startup words.
        case 1:
            for (unsigned index = 0; index < mixRoutes.size(); ++index)
                appendGain(mixRoutes[index], startup ? 0x0c : 0x0b,
                           interpolate(mixCurves[index % 2], value[1], 255), appendZ80);
            break;
        case 2:
            if (startup || !infinite) appendMid(middle(value) * 65535, startup, appendZ80);
            if (!startup && !infinite) appendBass(value, false, appendZ80);
            break;
        case 3:
            appendBass(value, startup, appendZ80);
            break;
        case 4:
        case 5:
            if (!startup || parameter == 5) appendDelayTaps(value, startup, appendZ80);
            break;
        case 6:
            for (const auto& route : shapeRoutes)
                appendGain(route, startup ? 0x0c : 0x0b,
                           interpolate(shapeCurves[route.curve], value[6], 254), appendZ80);
            break;
        case 15:
            if (startup || !infinite) appendRtHf(value[15], startup, appendZ80);
            break;
        case 16:
            for (const auto& route : cutoffRoutes)
                appendFilter(route, startup ? 0x1c : 0x1b, std::max<unsigned>(1, value[16]) << 10, appendZ80);
            break;
        case 17:
            for (const auto& route : crossoverRoutes)
                appendFilter(route, startup ? 0x1c : 0x1b, crossover(value[17]) << 8, appendZ80);
            break;
        case 18: {
            const auto amount = value[18] * 256u / 100u;
            for (const auto& item : diffusionRoutes) {
                const auto gain = std::min(amount * item.multiplier, unsigned{item.ceiling} << 6) << 2;
                appendFilter(item.route, startup ? 0x1e : 0x1d, gain, appendZ80);
            }
            break;
        }
        case 19:
            if (!startup) {
                appendMid(middle(value) * 65535, false, appendZ80);
                appendBass(value, false, appendZ80);
                appendDelayTaps(value, false, appendZ80);
            }
            break;
        case 20:
            if (startup) appendSpinSetup(value[20], appendZ80);
            else for (unsigned processor : {1u, 0u})
                emit(appendZ80, processor, 0x31, 1, {lo(value[20])});
            break;
        case 21: {
            const auto increment = std::min(wander(value[21]), (value[0] + 1u) * 1000u / 32u);
            for (unsigned processor : {1u, 0u})
                emit(appendZ80, processor, 0x35, 2, {hi(increment), lo(increment), 0});
            break;
        }
        case 22:
            for (const auto& route : internalRoutes)
                appendGain(route, startup ? 0x0a : 0x09, unsigned{value[22]} << 8, appendZ80);
            break;
        case 23:
            if (startup || !infinite) appendReverbLevel(value[23], startup, appendZ80);
            break;
        case 24:
            for (const auto& route : shelfRoutes)
                appendGain(route, startup ? 0x0a : 0x09, unsigned{value[24]} << 8, appendZ80);
            break;
        }
    }

    template <class Append>
    void appendMid(unsigned coefficient, bool startup, Append&& appendZ80) const {
        for (const auto& route : midRoutes)
            appendGain(route, startup ? 0x0c : 0x0b, coefficient, appendZ80);
    }

    template <class Append>
    void appendRtHf(unsigned value, bool startup, Append&& appendZ80) const {
        const auto gain = std::max(1u, std::min(value, 63u) / 4) << 12;
        for (const auto& route : rtHfRoutes)
            appendFilter(route, startup ? 0x1c : 0x1b, gain, appendZ80);
    }

    template <class Append>
    void appendReverbLevel(unsigned value, bool startup, Append&& appendZ80) const {
        for (const auto& route : levelRoutes)
            appendGain(route, startup ? 0x0a : 0x09, value << 8, appendZ80);
    }

    static unsigned sizeScale(unsigned size) { return 4 * (size + 1); }

private:
    struct GainRoute { std::uint8_t processor, slot, format, curve; };
    struct FilterRoute {
        GainRoute gain;
        std::uint8_t pairedSlot, fade;
    };
    struct DiffusionRoute {
        FilterRoute route;
        std::uint8_t multiplier, ceiling;
    };
    struct TapRoute {
        std::uint8_t processor, slot;
        std::uint16_t base, factor;
    };
    struct EchoRoute {
        GainRoute gain;
        std::uint16_t base;
        std::uint8_t fade;
    };
    struct SpinRoute { GainRoute first, second; };

    static constexpr std::array<int, 25> limits{
        38,255,64,9,255,255,255,205,26,205,26,205,26,205,26,63,63,92,99,19,48,255,254,254,255};
    std::array<GainRoute, 4> mixRoutes{};
    std::array<GainRoute, 6> midRoutes{};
    std::array<GainRoute, 2> bassRoutes{}, levelRoutes{}, shelfRoutes{};
    std::array<GainRoute, 8> internalRoutes{};
    std::array<GainRoute, 10> shapeRoutes{};
    std::array<TapRoute, 10> tapRoutes{};
    std::uint16_t spreadBias = 0;
    std::array<EchoRoute, 4> echoRoutes{};
    std::array<FilterRoute, 4> rtHfRoutes{};
    std::array<FilterRoute, 2> cutoffRoutes{}, crossoverRoutes{};
    std::array<DiffusionRoute, 4> diffusionRoutes{};
    std::array<SpinRoute, 8> spinRoutes{};
    std::array<std::uint8_t, 27> echoLevels{};
    // Mode dispatch and Size setup at Infinite use the adjacent ROM word as the time.
    std::array<std::uint16_t, 65> decayTimes{};
    std::array<std::uint8_t, 10> bassFactors{};
    std::array<std::array<std::uint16_t, 9>, 2> mixCurves{};
    std::array<std::array<std::uint16_t, 9>, 5> shapeCurves{};

    static std::uint16_t position(std::uint16_t raw, int limit) {
        return static_cast<std::uint16_t>(std::clamp<int>(static_cast<std::int16_t>(raw), 0, limit));
    }
    static std::uint8_t hi(unsigned value) { return static_cast<std::uint8_t>(value >> 8); }
    static std::uint8_t lo(unsigned value) { return static_cast<std::uint8_t>(value); }

    template <class Append>
    static void emit(Append& append, unsigned processor, std::uint8_t opcode, unsigned first,
                     std::initializer_list<std::uint8_t> data) {
        append(processor, opcode, first, data);
    }
    template <class Append>
    static void appendGain(const GainRoute& route, std::uint8_t opcode, unsigned gain, Append& append) {
        emit(append, route.processor, opcode, 2,
             {route.slot, route.format, lo(gain >> 24), lo(gain >> 16), hi(gain), lo(gain)});
    }
    template <class Append>
    static void appendFilter(const FilterRoute& route, std::uint8_t opcode, unsigned gain, Append& append) {
        emit(append, route.gain.processor, opcode, 2,
             {route.gain.slot, route.gain.format, 0, 0, hi(gain), lo(gain), route.pairedSlot, route.fade});
    }
    static unsigned interpolate(const std::array<std::uint16_t, 9>& curve, unsigned v, unsigned last) {
        if (v >= last) return curve.back();
        const auto segment = v / 32;
        const int from = curve[segment], to = curve[segment + 1];
        return from + (to - from) * static_cast<int>(v % 32) / 32;
    }

    static unsigned numerator(const Words& value) {
        return value[19] < 10 ? 53 : sizeScale(value[0]) * 159 / 48;
    }
    unsigned time(const Words& value) const {
        const auto millis = decayTimes[value[2]];
        return value[19] < 10 ? millis / 10 : millis;
    }
    double middle(const Words& value) const {
        return std::pow(10.0, -static_cast<double>(numerator(value)) / time(value));
    }
    template <class Append>
    void appendBass(const Words& value, bool startup, Append& append) const {
        double correction = 0.0;
        if (value[2] != 64) {
            const auto coefficient = middle(value);
            auto stored = static_cast<float>(coefficient);
            if (static_cast<double>(stored) > coefficient)
                stored = std::nextafter(stored, 0.0f);
            const double midGain = stored;
            const auto bassTime = time(value) * bassFactors[value[3]] / 10;
            correction = std::pow(10.0, -3.0 * numerator(value) / bassTime) / (midGain * midGain) - midGain;
        }
        const auto gain = static_cast<unsigned>(std::min(65535.0, std::abs(correction) * 65535));
        for (auto route : bassRoutes) {
            if (correction < 0) route.format |= 0x20;
            appendGain(route, startup ? 0x0a : 0x09, gain, append);
        }
    }

    template <class Append>
    void appendDelayTaps(const Words& value, bool startup, Append& append) const {
        const auto spread = value[19] < 10 ? value[5] * sizeScale(value[0]) / 160 : value[5];
        for (const auto& tap : tapRoutes) {
            const auto samples = tap.base + 96u * value[4] + tap.factor * (spread + spreadBias) / (256 + spreadBias);
            const auto address = 0xffffu - std::min(65536u, samples);
            if (startup) emit(append, tap.processor, 0x08, 1, {tap.slot, hi(address), lo(address)});
            else emit(append, tap.processor, 0x07, 1, {tap.slot, hi(address), lo(address), 5});
        }
    }

    template <class Append>
    void appendSpinSetup(unsigned spin, Append& append) const {
        std::array<std::uint8_t, 2> index{};
        std::array<std::uint8_t, 2> seen{};
        unsigned seenCount = 0;
        for (const auto& route : spinRoutes) {
            const auto processor = route.second.processor;
            if (index[route.first.processor] == 0) seen[seenCount++] = processor;
            emit(append, processor, 0x2f, 1,
                 {index[route.first.processor]++, route.first.slot, route.first.format,
                  route.second.slot, route.second.format});
        }
        for (unsigned i = seenCount; i > 0; --i)
            emit(append, seen[i - 1], 0x30, 1, {lo(spin)});
    }

    static unsigned crossover(unsigned value) {
        if (value >= 45) return 64 + 4 * (value - 45);
        if (value >= 29) return 30 + 2 * (value - 29);
        return std::max(1u, value);
    }
    static unsigned wander(unsigned value) {
        if (value <= 10) return value;
        if (value <= 30) return 10 + 2 * (value - 10);
        if (value <= 50) return 50 + 4 * (value - 30);
        return 130 + 8 * (value - 50);
    }
};

} // namespace lex480
