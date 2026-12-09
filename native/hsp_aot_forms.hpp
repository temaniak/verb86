#pragma once

// A compiled form contains the control decisions of an already decoded
// slot. The live delay address and multiplier digits remain in the slot.
constexpr std::uint32_t slotForm(const Slot& slot) noexcept {
    return slot.slave | (static_cast<unsigned>(slot.operation) << 1) |
        (unsigned{slot.ra} << 4) | (unsigned{slot.wa} << 6) | (unsigned{slot.flags} << 8) |
        (unsigned{slot.shift} << 16) | (static_cast<unsigned>(slot.memory) << 21) |
        (unsigned{slot.wetAddress} << 24);
}

constexpr Slot fixedSlot(std::uint32_t form, std::uint16_t delay, std::uint16_t digit) noexcept {
    return {delay, digit, static_cast<std::uint8_t>(form & 1), static_cast<Operation>((form >> 1) & 7),
        static_cast<std::uint8_t>((form >> 4) & 3), static_cast<std::uint8_t>((form >> 6) & 3),
        static_cast<std::uint8_t>((form >> 8) & 255), static_cast<std::uint8_t>((form >> 16) & 31),
        static_cast<MemoryCycle>((form >> 21) & 7), static_cast<std::uint8_t>(form >> 24)};
}

[[maybe_unused]] constexpr std::uint64_t clockForm(const std::array<Slot, 2>& slots) noexcept {
    return slotForm(slots[0]) | (std::uint64_t{slotForm(slots[1])} << 32);
}

#ifdef LEX480_HSP_AOT_COLLECT
struct CollectedClock {
    std::uint64_t form = 0, hits = 0;
};

constexpr unsigned collectionCapacity = 8192;
std::array<CollectedClock, collectionCapacity> collectedClocks{};
std::array<std::array<std::uint32_t, 2 * words>, 16> collectedFrames{};
unsigned collectedFrameCount = 0;

void collectClock(const std::array<Slot, 2>& slots) noexcept {
    const auto form = clockForm(slots);
    const auto hash = (form ^ (form >> 31)) * 0x9e3779b97f4a7c15ull;
    const auto first = (hash >> 51) ^ hash;
    for (unsigned probe = 0; probe < collectionCapacity; ++probe) {
        auto& entry = collectedClocks[(first + probe) & (collectionCapacity - 1)];
        if (entry.form == 0 || entry.form == form) {
            entry.form = form;
            ++entry.hits;
            return;
        }
    }
}

void collectFrame(const Slot* slots) noexcept {
    std::array<std::uint32_t, 2 * words> form;
    for (unsigned i = 0; i < form.size(); ++i) form[i] = slotForm(slots[i]);
    if (std::find(collectedFrames.begin(), collectedFrames.begin() + collectedFrameCount, form) ==
        collectedFrames.begin() + collectedFrameCount && collectedFrameCount < collectedFrames.size())
        collectedFrames[collectedFrameCount++] = form;
}
#endif
