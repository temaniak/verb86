#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <span>

namespace lex480 {

class EffectsControls {
public:
    using Words = std::array<std::uint16_t, 15>;

    explicit EffectsControls(std::span<const std::uint8_t> hostRom) {
        const auto byte = [&](unsigned address) { return hostRom[address - 0x20000]; };
        const auto word = [&](unsigned address) {
            return static_cast<std::uint16_t>(unsigned{byte(address)} * 256 + byte(address + 1));
        };
        const auto gainRoute = [&](unsigned address) {
            return GainRoute{byte(address), byte(address + 1), byte(address + 2)};
        };
        const auto filterRoute = [&](unsigned address) {
            return FilterRoute{gainRoute(address), byte(address + 5), byte(address + 6)};
        };
        const auto delayRoute = [&](unsigned address) {
            return DelayRoute{byte(address), byte(address + 1), word(address + 2), byte(address + 4)};
        };

        for (unsigned index = 0; index < segments.size(); ++index) {
            const auto address = 0x09be9a + 16 * index;
            segments[index] = {
                byte(address), byte(address + 8), byte(address + 6), word(address + 4), word(address + 12)};
        }

        for (unsigned index = 0; index < feedbackLevels.size(); ++index)
            feedbackLevels[index] = byte(0x0a6cd0 + index);
        for (unsigned index = 0; index < slopeCurve.size(); ++index) {
            slopeCurve[index] = word(0x0a6a84 + 2 * index);
            mixCurves[0][index] = word(0x0a6c7c + 2 * index); // Wet
            mixCurves[1][index] = word(0x0a6c6a + 2 * index); // Dry
        }

        for (unsigned index = 0; index < inputBlend.size(); ++index) {
            inputBlend[index] = filterRoute(0x09c08c + 8 * index);
            feedbackDelay[index] = delayRoute(0x09c09e + 6 * index);
            feedbackGain[index] = gainRoute(0x09c0ac + 4 * index);
            inputDelay[index] = delayRoute(0x09c106 + 6 * index);
        }
        for (unsigned index = 0; index < mixRoutes.size(); ++index) {
            mixRoutes[index] = gainRoute(0x09c0b6 + 4 * index);
            highPass[index] = filterRoute(0x09c114 + 18 * (index / 2) + 8 * (index % 2));
        }
        for (unsigned index = 0; index < diffusion.size(); ++index) {
            const auto address = 0x09c0c8 + 10 * index;
            diffusion[index] = {
                {gainRoute(address), byte(address + 7), byte(address + 8)}, byte(address + 4), byte(address + 5)};
        }
        for (unsigned index = 0; index < spinRoutes.size(); ++index) {
            const auto address = 0x09bfea + 8 * index;
            spinRoutes[index] = {byte(address), byte(address + 4), byte(address + 1), byte(address + 2),
                                 byte(address + 5), byte(address + 6)};
        }
    }

    // Callback receives processor, opcode, first mailbox byte and payload.
    // The consumer issues the next packet after the previous Z80 RETI.
    template <class Append>
    void append(unsigned parameter, std::span<const std::uint16_t, 15> words, bool startup,
                Append&& appendZ80) const {
        if (parameter >= limits.size()) return;
        Words value;
        for (unsigned index = 0; index < limits.size(); ++index)
            value[index] = static_cast<std::uint16_t>(std::clamp<int>(
                static_cast<std::int16_t>(words[index]), 0, limits[index]));

        switch (parameter) {
        case 0:
            if (!startup) appendEnvelope(value, appendZ80);
            break;
        case 1:
            if (!startup) {
                appendSlope(value, false, appendZ80);
                appendEnvelope(value, appendZ80);
            }
            break;
        case 2:
            appendSlope(value, startup, appendZ80);
            break;
        case 3:
            appendEnvelope(value, appendZ80);
            break;
        case 4:
        case 14: {
            const auto increment = wander(value[4]);
            for (unsigned processor : {1u, 0u})
                emit(appendZ80, processor, 0x35, 2, {hi(increment), lo(increment), lo(value[14])});
            break;
        }
        case 5:
            if (startup) appendSpinSetup(value[5], appendZ80);
            else for (unsigned processor : {1u, 0u})
                emit(appendZ80, processor, 0x31, 1, {lo(value[5])});
            break;
        case 6:
            for (const auto& route : inputBlend)
                appendFilter(route, startup ? 0x1c : 0x1b, std::max<unsigned>(1, value[6]) << 10, appendZ80);
            break;
        case 7:
        case 11:
            for (const auto& route : parameter == 7 ? feedbackDelay : inputDelay) {
                const auto address = 0xffffu - (route.base + value[parameter] * 96u);
                if (startup) emit(appendZ80, route.processor, 0x08, 1, {route.slot, hi(address), lo(address)});
                else emit(appendZ80, route.processor, 0x07, 1, {route.slot, hi(address), lo(address), route.fade});
            }
            break;
        case 8:
            for (const auto& route : feedbackGain)
                appendGain(route, startup ? 0x0a : 0x09, unsigned{feedbackLevels[value[8]]} << 8, appendZ80);
            break;
        case 9:
            for (unsigned index = 0; index < mixRoutes.size(); ++index)
                appendGain(mixRoutes[index], startup ? 0x0c : 0x0b, mixGain(value[9], index % 2), appendZ80);
            break;
        case 10: {
            const auto amount = value[10] * 256u / 100u;
            for (const auto& item : diffusion) {
                const auto coefficient = std::min(amount * item.multiplier, unsigned{item.ceiling} << 6) << 2;
                appendFilter(item.route, startup ? 0x1e : 0x1d, coefficient, appendZ80);
            }
            break;
        }
        case 12:
        case 13:
            for (unsigned lane = 0; lane < 2; ++lane)
                appendFilter(highPass[2 * (parameter - 12) + lane], startup ? 0x1c : 0x1b,
                             (value[parameter] / 4) << 12, appendZ80);
            break;
        }
    }

private:
    struct Segment {
        std::uint8_t startProcessor, endProcessor, position;
        std::uint16_t startBase, endBase;
    };
    struct GainRoute { std::uint8_t processor, slot, format; };
    struct FilterRoute {
        GainRoute gain;
        std::uint8_t otherSlot, fade;
    };
    struct DelayRoute {
        std::uint8_t processor, slot;
        std::uint16_t base;
        std::uint8_t fade;
    };
    struct DiffusionRoute {
        FilterRoute route;
        std::uint8_t multiplier, ceiling;
    };
    struct SpinRoute {
        std::uint8_t firstProcessor, secondProcessor, firstSlot, firstFormat, secondSlot, secondFormat;
    };

    static constexpr std::array<int, 15> limits{127,9,255,255,255,48,63,255,26,255,99,255,63,63,1};
    std::array<Segment, 20> segments{};
    std::array<SpinRoute, 20> spinRoutes{};
    std::array<std::uint16_t, 9> slopeCurve{};
    std::array<std::array<std::uint16_t, 9>, 2> mixCurves{};
    std::array<std::uint8_t, 27> feedbackLevels{};
    std::array<FilterRoute, 2> inputBlend{};
    std::array<DelayRoute, 2> feedbackDelay{}, inputDelay{};
    std::array<GainRoute, 2> feedbackGain{};
    std::array<GainRoute, 4> mixRoutes{};
    std::array<FilterRoute, 4> highPass{};
    std::array<DiffusionRoute, 6> diffusion{};

    static std::uint8_t hi(unsigned value) { return static_cast<std::uint8_t>(value >> 8); }
    static std::uint8_t lo(unsigned value) { return static_cast<std::uint8_t>(value); }

    template <class Append>
    static void emit(Append& append, unsigned processor, std::uint8_t opcode, unsigned first,
                     std::initializer_list<std::uint8_t> bytes) {
        append(processor, opcode, first, bytes);
    }
    template <class Append>
    static void appendGain(const GainRoute& route, std::uint8_t opcode, unsigned value, Append& append) {
        emit(append, route.processor, opcode, 2, {route.slot, route.format, 0, 0, hi(value), lo(value)});
    }
    template <class Append>
    static void appendFilter(const FilterRoute& route, std::uint8_t opcode, unsigned value, Append& append) {
        emit(append, route.gain.processor, opcode, 2,
             {route.gain.slot, route.gain.format, 0, 0, hi(value), lo(value), route.otherSlot, route.fade});
    }

    int mixGain(unsigned value, unsigned channel) const {
        const auto& curve = mixCurves[channel];
        if (value == 255) return curve.back();
        const auto index = value / 32;
        const int from = curve[index], to = curve[index + 1];
        return from + (to - from) * static_cast<int>(value % 32) / 32;
    }

    int slopeGain(unsigned coordinate) const {
        if (coordinate == 256) return slopeCurve.back() >> 4;
        const auto index = coordinate / 32;
        const int from = slopeCurve[index], to = slopeCurve[index + 1];
        return (from + (((to - from) * static_cast<int>(coordinate % 32)) >> 5)) >> 4;
    }

    static unsigned wander(unsigned value) {
        if (value <= 10) return value;
        if (value <= 30) return 10 + 2 * (value - 10);
        if (value <= 50) return 50 + 4 * (value - 30);
        return 130 + 8 * (value - 50);
    }

    template <class Append>
    void appendSlope(const Words& value, bool startup, Append& append) const {
        const int count = value[1];
        // The last two Slope positions select the exact rising endpoint.
        const int slope = value[2] >= 254 ? 256 : value[2];
        std::array<int, 20> weights{};
        for (unsigned index = 0; index < segments.size(); ++index) {
            const int position = segments[index].position;
            if (position > count) continue;
            const auto coordinate = count == 0 ? 254 : position * (2 * slope - 256) / count + 256 - slope;
            weights[index] = slopeGain(coordinate);
        }
        int energy = 0;
        for (int index = 0; index < count; ++index)
            energy += weights[index] * weights[index];
        // V4.10 normalizes against the first staircase step covering the energy.
        int norm = 300;
        while (norm * norm < energy)
            norm += norm / 8;

        std::array<std::uint8_t, 2> position{};
        for (unsigned index = 0; index < segments.size(); ++index) {
            const auto processor = segments[index].startProcessor;
            emit(append, processor, startup ? 0x32 : 0x33, 1,
                 {position[processor]++, lo(std::min(254, (weights[index] << 8) / norm))});
        }
    }

    template <class Append>
    void appendEnvelope(const Words& value, Append& append) const {
        const unsigned preDelay = 96u * value[0];
        const unsigned length = 96u * value[3];
        const unsigned divisions = 2u * value[1] + 1;
        std::array<std::uint8_t, 2> position{};
        for (const auto& segment : segments) {
            const unsigned step = 2u * segment.position;
            const auto start = std::min(0xffffu, preDelay + segment.startBase + length * step / divisions);
            const auto end = std::min(0xffffu, preDelay + segment.endBase + length * (step + 1) / divisions);
            emit(append, segment.endProcessor, 0x34, 1,
                 {position[segment.startProcessor]++, hi(start), lo(start), hi(end), lo(end)});
        }
    }

    template <class Append>
    void appendSpinSetup(unsigned spin, Append& append) const {
        std::array<std::uint8_t, 2> position{};
        for (const auto& route : spinRoutes)
            emit(append, route.secondProcessor, 0x2f, 1,
                 {position[route.firstProcessor]++, route.firstSlot, route.firstFormat,
                  route.secondSlot, route.secondFormat});
        for (unsigned processor : {1u, 0u})
            emit(append, processor, 0x30, 1, {lo(spin)});
    }
};

} // namespace lex480
