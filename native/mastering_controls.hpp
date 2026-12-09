#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <span>

namespace lex480 {

class MasteringCurves {
public:
    explicit MasteringCurves(std::span<const std::uint8_t> hostRom) {
        std::copy_n(hostRom.begin() + levelTableBase - 0x20000, gainTables.size(), gainTables.begin());
        for (unsigned index = 0; index < sine.size(); ++index) {
            const auto word = [&](unsigned address) {
                const auto offset = address - 0x20000 + 2 * index;
                return static_cast<std::uint16_t>(unsigned{hostRom[offset]} * 256 + hostRom[offset + 1]);
            };
            sine[index] = word(0x0a6c7c);
            cosine[index] = word(0x0a6c6a);
        }
    }

    unsigned table(unsigned address) const noexcept { return gainTables[address - levelTableBase]; }

    // The front panel coarse and fine positions share the three-stage ROM gain curve.
    std::array<unsigned, 3> level(unsigned position) const noexcept {
        if (position == 0) return {0, 0, 0};
        if (position < 25) return {0, 0, table(0x0a4082 + position - 1) >> 2};
        if (position < 49) return {0, 0, table(0x0a4082 + position - 25)};
        if (position < 73) return {0, 0, table(0x0a4082 + position - 49) << 2};
        if (position < 97) return {0, 0, table(0x0a4082 + position - 73) << 4};
        if (position < 121) return {0, 0, table(0x0a4082 + position - 97) << 6};
        if (position < 145) return {0, 0, table(0x0a403a + position - 121) << 8};
        if (position < 169) return {table(0x0a406a + position - 145) << 8, 0, 0x8000};
        if (position < 173) return {0x8000, 0, 0x8000};
        if (position < 187) return {0x8000, 0, table(0x0a4052 + position - 173) << 8};
        if (position < 197) return {table(0x0a4060 + position - 187) << 8, 0, 0xff00};
        return {0xff00, table(0x0a409a + position - 197) << 8, 0xff00};
    }

    int interpolateSine(unsigned position, unsigned range) const noexcept {
        return interpolate(position, range, sine);
    }

    int interpolateCosine(unsigned position, unsigned range) const noexcept {
        return interpolate(position, range, cosine);
    }

    std::array<unsigned, 2> balance(unsigned position) const noexcept {
        if (position >= 127 && position <= 129) return {0x10000, 0x10000};
        const auto gain = [](int coefficient) { return static_cast<unsigned>(45 * coefficient / 32); };
        return {gain(interpolateSine(position + 1, 256)), gain(interpolateCosine(position + 1, 256))};
    }

private:
    static constexpr unsigned levelTableBase = 0x0a403a;
    std::array<std::uint8_t, 0x0a40d6 - levelTableBase> gainTables{};
    std::array<std::uint16_t, 9> sine{}, cosine{};

    int interpolate(unsigned position, unsigned range, const std::array<std::uint16_t, 9>& curve) const noexcept {
        if (position == range) return curve.back();
        const auto width = range / 8;
        const auto segment = position / width;
        const int from = curve[segment], to = curve[segment + 1];
        return from + (to - from) * static_cast<int>(position % width) / static_cast<int>(width);
    }
};

class MasteringControls {
public:
    using Words = std::array<std::uint16_t, 21>;

    MasteringControls(std::span<const std::uint8_t> hostRom, bool stereoAdjust) : stereo(stereoAdjust), curves(hostRom) {
        const auto copy = [hostRom](unsigned address, auto& data) {
            std::copy_n(hostRom.begin() + address - 0x20000, data.size(), data.begin());
        };
        copy(stereo ? 0x0a3ca8 : 0x0aaab2, descriptors);
    }

    template <class Append>
    void appendSetup(const Words& values, Append&& append) {
        send(append, 0, 0x10, 2, {0x00, 0x1c});
        send(append, 0, 0x10, 2, {0x02, 0x1d});
        send(append, 1, 0x10, 2, {0x4c, 0x18});
        send(append, 1, 0x10, 2, {0x4e, 0x19});
        if (stereo) {
            send(append, 1, 0x10, 2, {0x46, 0x10});
            send(append, 1, 0x10, 2, {0x4a, 0x10});
        } else {
            send(append, 0, 0x10, 2, {0x0e, 0x11});
            send(append, 1, 0x10, 2, {0x08, 0x10});
            send(append, 1, 0x10, 2, {0x0c, 0x10});
        }
        send(append, stereo ? 0 : 1, 0x28, 1, {});
        for (unsigned parameter = 0; parameter < (stereo ? 21u : 17u); ++parameter)
            appendParameter(parameter, values, true, append);
        for (unsigned processor : {0u, 1u})
            send(append, processor, 0x04, 1, {});
    }

    template <class Append>
    void appendParameter(unsigned parameter, const Words& values, bool setup, Append&& append) {
        if (parameter >= (stereo ? 21u : 17u)) return;
        const auto row = stereo ? stereoDescriptors[parameter] : ponsDescriptors[parameter];
        const auto limit = stereo ? stereoLimits[parameter] : ponsLimits[parameter];
        const auto value = clamped(values[parameter], limit);
        const auto control = stereo ? stereoControl[parameter] : ponsControl[parameter];
        switch (control) {
        case Control::Level:
            appendLevel(values, setup, append);
            break;
        case Control::FineLevel:
            if (!setup) appendLevel(values, false, append);
            break;
        case Control::Eq:
            appendEq(row, eqGain(value), setup, append);
            break;
        case Control::Spatial:
            appendEq(row, spatialGain(value), setup, append);
            break;
        case Control::Crossover:
            appendCrossover(row, value, setup, append);
            break;
        case Control::Rotation:
            appendRotation(row, value, setup, append);
            break;
        case Control::Balance:
            appendBalance(row, value, setup, append);
            break;
        case Control::Delay:
            for (unsigned index = 0; index < byte(row); ++index) {
                const unsigned lane = row + 2 + 6 * index;
                appendDelay(lane, word(lane + 2) + value, setup, append);
            }
            break;
        case Control::StereoFlip: {
            const auto swapped = value >= 2;
            const auto flip = 10 + value % 2;
            appendDelay(row + 2, swapped ? flip : 0, setup, append);
            appendDelay(row + 8, swapped ? 0 : flip, setup, append);
            break;
        }
        case Control::Offset:
            appendSignedGain(row, 661 * (static_cast<int>(value) - 99), setup, append);
            break;
        case Control::ByteGain:
            for (unsigned index = 0; index < word(row); ++index)
                appendGain(row + 2 + 4 * index, value << 8, setup ? 0x0a : 0x09, append);
            break;
        case Control::Pons:
            appendPons(row, value, setup, append);
            break;
        }
    }

private:
    enum class Control : std::uint8_t {
        Level, FineLevel, Eq, Spatial, Crossover, Rotation, Balance, Delay, StereoFlip, Offset, ByteGain, Pons
    };
    using enum Control;
    static constexpr std::array<unsigned, 21> stereoDescriptors{
        0x00, 0x1c, 0x20, 0x2a, 0x34, 0x3e, 0x48, 0x52, 0x64, 0x76, 0x88,
        0x92, 0xa4, 0xb6, 0xc4, 0xd2, 0xe0, 0xe4, 0xe8, 0xf2, 0xfc};
    static constexpr std::array<unsigned, 17> ponsDescriptors{
        0x00, 0x1c, 0x20, 0x2a, 0x34, 0x3e, 0x48, 0x52, 0x64, 0x76, 0x88, 0x9a, 0xa8,
        0xb2, 0xd4, 0xde, 0xe8};
    static constexpr std::array<Control, 21> stereoControl{
        Level, FineLevel, Eq, Eq, Eq, Eq, Spatial, Crossover, Crossover, Crossover, Eq,
        Rotation, Balance, Delay, Delay, StereoFlip, Offset, Offset, ByteGain, ByteGain, ByteGain};
    static constexpr std::array<Control, 17> ponsControl{
        Level, FineLevel, Spatial, Eq, Eq, Eq, Eq, Crossover, Crossover, Rotation, Balance,
        Delay, ByteGain, Pons, ByteGain, ByteGain, ByteGain};
    static constexpr std::array<int, 21> stereoLimits{
        220, 31, 49, 49, 49, 49, 49, 63, 63, 63, 49, 127, 255, 1, 1, 3, 198, 198, 2, 29, 4};
    static constexpr std::array<int, 17> ponsLimits{
        220, 31, 49, 49, 49, 49, 49, 63, 63, 127, 255, 3, 255, 1, 30, 4, 255};
    bool stereo;
    std::array<std::uint8_t, 0x0a3dae - 0x0a3ca8> descriptors{};
    MasteringCurves curves;
    std::array<unsigned, 3> levelGains{};

    static unsigned clamped(std::uint16_t value, int limit) noexcept {
        return static_cast<unsigned>(std::clamp<int>(static_cast<std::int16_t>(value), 0, limit));
    }
    static std::uint8_t low(unsigned value) noexcept { return static_cast<std::uint8_t>(value); }
    std::uint8_t byte(unsigned index) const noexcept { return descriptors[index]; }
    unsigned word(unsigned index) const noexcept { return unsigned{byte(index)} * 256 + byte(index + 1); }

    template <class Append>
    static void send(Append& append, unsigned processor, std::uint8_t opcode, unsigned first,
                     std::initializer_list<std::uint8_t> payload) {
        append(processor, opcode, first, std::span(payload.begin(), payload.size()));
    }

    template <class Append>
    void appendGain(unsigned row, unsigned value, std::uint8_t opcode, Append& append,
                    std::uint8_t formatMask = 0) const {
        send(append, byte(row), opcode, 2, {byte(row + 1), low(byte(row + 2) ^ formatMask),
                                           low(value >> 24), low(value >> 16), low(value >> 8), low(value)});
    }

    template <class Append>
    void appendSignedGain(unsigned row, int value, bool setup, Append& append) const {
        appendGain(row, static_cast<unsigned>(value < 0 ? -value : value), setup ? 0x0a : 0x09,
                   append, value < 0 ? 0x20 : 0);
    }

    template <class Append>
    void appendLevel(const Words& values, bool setup, Append& append) {
        const int effective = static_cast<int>(clamped(values[0], 220) + clamped(values[1], 31)) - 16;
        const auto gains = curves.level(static_cast<unsigned>(std::clamp(effective, 0, 220)));
        for (unsigned channel = 0; channel < 2; ++channel) {
            const unsigned row = 4 + 12 * channel;
            const auto emitGain = [&](unsigned stage) {
                appendGain(row + 4 * stage, gains[stage], setup ? 0x0a : 0x09, append);
            };
            if (setup) {
                for (unsigned stage : {0u, 1u, 2u}) emitGain(stage);
            } else {
                for (unsigned stage : {2u, 0u, 1u})
                    if (levelGains[stage] != gains[stage]) emitGain(stage);
            }
        }
        levelGains = gains;
    }

    int eqGain(unsigned value) const noexcept {
        if (value == 0) return -0xff00;
        if (value == 25) return 0;
        if (value < 13) return -static_cast<int>(curves.table(0x0a40ca + 12 - value) << 8);
        if (value < 25) return -static_cast<int>(curves.table(0x0a40be + 24 - value) << 8);
        return static_cast<int>(curves.table(0x0a40a5 + value / 2) << 8);
    }

    int spatialGain(unsigned value) const noexcept {
        if (value == 25) return 0;
        if (value < 25) return static_cast<int>(curves.table(0x0a40b2 + (24 - std::max(1u, value)) / 2) << 8);
        return -static_cast<int>(curves.table(0x0a40b2 + (value - 26) / 2) << 8);
    }

    template <class Append>
    void appendEq(unsigned row, int gain, bool setup, Append& append) const {
        for (unsigned index = 0; index < word(row); ++index)
            appendSignedGain(row + 2 + 4 * index, gain, setup, append);
    }

    template <class Append>
    void appendCrossover(unsigned row, unsigned value, bool setup, Append& append) const {
        const auto coefficient = std::max(1u, value) << 10;
        for (unsigned index = 0; index < byte(row); ++index) {
            const auto lane = row + 2 + 8 * index;
            send(append, byte(lane), setup ? 0x1c : 0x1b, 2, {byte(lane + 1), byte(lane + 2), 0, 0,
                  low(coefficient >> 8), low(coefficient), byte(lane + 5), byte(lane + 6)});
        }
    }

    template <class Append>
    void appendRotation(unsigned row, unsigned value, bool setup, Append& append) const {
        const auto angle = static_cast<int>(value) - 64;
        int cross = 0;
        unsigned center = 0x10000;
        if (angle < -1 || angle > 1) {
            const auto position = static_cast<unsigned>(angle < 0 ? -angle : angle) - 1;
            const int magnitude = curves.interpolateSine(position, 128);
            cross = angle < 0 ? magnitude : -magnitude;
            center = static_cast<unsigned>(curves.interpolateCosine(position, 128));
        }
        appendSignedGain(row + 2, cross, setup, append);
        appendGain(row + 6, center, setup ? 0x0a : 0x09, append);
        appendSignedGain(row + 10, -cross, setup, append);
        appendGain(row + 14, center, setup ? 0x0a : 0x09, append);
    }

    template <class Append>
    void appendBalance(unsigned row, unsigned value, bool setup, Append& append) const {
        const auto command = setup ? 0x0c : 0x0b;
        const auto [left, right] = curves.balance(value);
        for (unsigned index = 0; index < byte(row); ++index) {
            const auto lane = row + 2 + 8 * index;
            appendGain(lane, left, command, append);
            appendGain(lane + 4, right, command, append);
        }
    }

    template <class Append>
    void appendDelay(unsigned row, unsigned samples, bool setup, Append& append) const {
        const auto address = 0xffffu - samples;
        if (setup) send(append, byte(row), 0x08, 1, {byte(row + 1), low(address >> 8), low(address)});
        else send(append, byte(row), 0x07, 1, {byte(row + 1), low(address >> 8), low(address), byte(row + 4)});
    }

    template <class Append>
    void appendPons(unsigned row, unsigned value, bool setup, Append& append) const {
        constexpr std::array<unsigned, 4> enabledGains{0x18000, 0x8000, 0xc000, 0xc000};
        for (unsigned index = 0; index < byte(row); ++index)
            for (unsigned tap = 0; tap < enabledGains.size(); ++tap)
                appendGain(row + 2 + 16 * index + 4 * tap, value == 1 ? enabledGains[tap] : 0,
                           setup ? 0x0a : 0x09, append);
    }
};

} // namespace lex480
