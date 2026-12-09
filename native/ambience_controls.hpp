#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <span>

namespace lex480 {

class AmbienceControls {
public:
    using Words = std::array<std::uint16_t, 11>;
    static constexpr unsigned size = 0;

    explicit AmbienceControls(std::span<const std::uint8_t> hostRom) {
        std::copy_n(hostRom.begin() + descriptorBase - 0x20000, descriptors.size(), descriptors.begin());
        const auto word = [&](unsigned address) {
            const auto offset = address - 0x20000;
            return unsigned{hostRom[offset]} * 256 + hostRom[offset + 1];
        };
        for (unsigned index = 0; index < decayGains.size(); ++index) {
            const auto time = word(0x0a6d9a + 2 * index) / 10;
            decayGains[index] = static_cast<std::uint16_t>(65535 * std::pow(10.0, -250.0 / time));
        }
        for (unsigned index = 0; index < wetCurve.size(); ++index) {
            wetCurve[index] = static_cast<std::uint16_t>(word(0x0a6c7c + 2 * index));
            dryCurve[index] = static_cast<std::uint16_t>(word(0x0a6c6a + 2 * index));
        }
    }

    static unsigned position(const Words& words, unsigned parameter) noexcept {
        constexpr std::array<int, 11> limits{44, 255, 63, 127, 63, 48, 255, 99, 0, 1199, 1199};
        return static_cast<unsigned>(std::clamp<int>(static_cast<std::int16_t>(words[parameter]), 0,
                                                      limits[parameter]));
    }

    template <class Append>
    void appendSetup(const Words& words, Append&& append) const {
        for (unsigned processor : {0u, 1u})
            emit(append, processor, 0x01, 1, {42});
        emit(append, 0, 0x10, 2, {0x00, 0x1c});
        emit(append, 1, 0x10, 2, {0x02, 0x1d});
        emit(append, 0, 0x10, 2, {0x4c, 0x18});
        emit(append, 1, 0x10, 2, {0x4e, 0x19});
        for (std::uint8_t slot : {0x1e, 0x2a, 0x36, 0x3a})
            emit(append, 0, 0x10, 2, {slot, 0x11});
        for (std::uint8_t slot : {0x22, 0x2c, 0x34, 0x3c})
            emit(append, 1, 0x10, 2, {slot, 0x10});
        appendSize(position(words, size), append);
        for (unsigned parameter : {1u, 2u, 3u, 4u, 5u, 6u, 7u, 9u, 10u})
            appendControl(parameter, words, true, append);
        for (unsigned processor : {0u, 1u})
            emit(append, processor, 0x04, 1, {});
    }

    template <class Append>
    void appendControl(unsigned parameter, const Words& words, bool setup, Append&& append) const {
        if (parameter == size || parameter >= words.size()) return;
        const auto value = position(words, parameter);
        switch (parameter) {
        case 1:
            for (unsigned index = 0; index < 4; ++index) {
                const auto row = offset(0x0a677a + 4 * index);
                const auto& curve = index % 2 == 0 ? wetCurve : dryCurve;
                appendGain(row, setup ? 0x0c : 0x0b, mixGain(value, curve), append);
            }
            break;
        case 2:
            for (unsigned index = 0; index < 2; ++index)
                appendGain(offset(0x0a6792 + 4 * index), setup ? 0x0c : 0x0b, decayGains[value], append);
            if (!setup) appendLevel(position(words, 3), false, append);
            break;
        case 3:
            appendLevel(value, setup, append);
            break;
        case 4:
            for (unsigned index = 0; index < 2; ++index)
                appendFilter(offset(0x0a67a6 + 8 * index), setup ? 0x1c : 0x1b,
                             std::max(1u, value / 4) << 12, 5, append);
            break;
        case 5:
            if (setup) appendSpinTaps(append);
            for (unsigned processor : {0u, 1u})
                emit(append, processor, setup ? 0x30 : 0x31, 1, {low(value)});
            break;
        case 6: {
            const auto increment = std::min(wanderIncrement(value), (position(words, size) + 1) * 1000 / 32);
            for (unsigned processor : {1u, 0u})
                emit(append, processor, 0x35, 2, {high(increment), low(increment), 0});
            break;
        }
        case 7: {
            const auto amount = value * 256 / 100;
            for (unsigned index = 0; index < 4; ++index) {
                const auto row = offset(0x0a6832 + 10 * index);
                const auto gain = std::min(amount * byte(row + 4), unsigned{byte(row + 5)} << 6) << 2;
                appendFilter(row, setup ? 0x1e : 0x1d, gain, 7, append);
            }
            break;
        }
        case 9:
        case 10:
            for (unsigned index = 0; index < 2; ++index) {
                const auto row = offset(0x0a6864 + 14 * (parameter - 9) + 6 * index);
                const auto address = 0xffffu - (unsigned{word(row + 2)} + 4 * value);
                if (setup) emit(append, byte(row), 0x08, 1, {byte(row + 1), high(address), low(address)});
                else emit(append, byte(row), 0x07, 1, {byte(row + 1), high(address), low(address), byte(row + 4)});
            }
            break;
        }
    }

private:
    static constexpr unsigned descriptorBase = 0x0a6756;
    std::array<std::uint8_t, 0x0a687e - descriptorBase> descriptors{};
    std::array<std::uint16_t, 64> decayGains{};
    std::array<std::uint16_t, 9> wetCurve{}, dryCurve{};

    static unsigned offset(unsigned address) noexcept { return address - descriptorBase; }
    static std::uint8_t low(unsigned value) noexcept { return static_cast<std::uint8_t>(value); }
    static std::uint8_t high(unsigned value) noexcept { return low(value >> 8); }
    std::uint8_t byte(unsigned index) const noexcept { return descriptors[index]; }
    std::uint16_t word(unsigned index) const noexcept {
        return static_cast<std::uint16_t>(unsigned{byte(index)} * 256 + byte(index + 1));
    }

    static unsigned mixGain(unsigned value, const std::array<std::uint16_t, 9>& curve) noexcept {
        if (value == 255) return curve.back();
        const auto step = value / 32;
        const int from = curve[step], to = curve[step + 1];
        return static_cast<unsigned>(from + (to - from) * static_cast<int>(value % 32) / 32);
    }

    static unsigned wanderIncrement(unsigned value) noexcept {
        if (value <= 10) return value;
        if (value <= 30) return 10 + 2 * (value - 10);
        if (value <= 50) return 50 + 4 * (value - 30);
        return 130 + 8 * (value - 50);
    }

    template <class Append>
    static void emit(Append& append, unsigned processor, std::uint8_t command, unsigned first,
                     std::initializer_list<std::uint8_t> data) {
        append(processor, command, first, std::span(data.begin(), data.size()));
    }

    template <class Append>
    void appendGain(unsigned row, std::uint8_t command, unsigned gain, Append& append) const {
        emit(append, byte(row), command, 2, {byte(row + 1), byte(row + 2), 0, 0, high(gain), low(gain)});
    }

    template <class Append>
    void appendLevel(unsigned value, bool setup, Append& append) const {
        for (unsigned index = 0; index < 2; ++index)
            appendGain(offset(0x0a679c + 4 * index), setup ? 0x0a : 0x09, value << 8, append);
    }

    template <class Append>
    void appendFilter(unsigned row, std::uint8_t command, unsigned gain, unsigned pair, Append& append) const {
        emit(append, byte(row), command, 2, {byte(row + 1), byte(row + 2), 0, 0, high(gain), low(gain),
                                            byte(row + pair), byte(row + pair + 1)});
    }

    template <class Append>
    void appendSize(unsigned position, Append& append) const {
        // The size descriptor interpolates from 1 to 41 using a 45-position divisor.
        const unsigned scale = 4 * (45 + 40 * position) / 45;
        const unsigned secondary = (2 * scale - 16) & 0xffff;
        for (unsigned lane = 0; lane < 2; ++lane) {
            const auto row = offset(0x0a6760 + 12 * lane);
            std::array<std::uint8_t, 12> data{high(scale), low(scale), high(secondary), low(secondary)};
            std::copy_n(descriptors.begin() + row + 2, 8, data.begin() + 4);
            append(byte(row), 0x36, 2, std::span<const std::uint8_t>(data));
        }
    }

    template <class Append>
    void appendSpinTaps(Append& append) const {
        std::array<std::uint8_t, 2> index{};
        for (unsigned tap = 0; tap < 14; ++tap) {
            const auto row = offset(0x0a67b8 + 8 * tap);
            emit(append, byte(row + 4), 0x2f, 1,
                 {index[byte(row)]++, byte(row + 1), byte(row + 2), byte(row + 5), byte(row + 6)});
        }
    }
};

} // namespace lex480
