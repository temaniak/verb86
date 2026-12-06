#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

// Convert the test plug-in's two-machine session to the published format
// from before Global Dry/Wet. The wrapper's own bytes stay with the caller.
inline std::vector<std::uint8_t> verb86V2Fixture(std::span<const std::uint8_t> session) {
    constexpr std::size_t headerBytes = 24;
    constexpr std::size_t legacyWords = 245 * sizeof(std::uint32_t);
    constexpr std::size_t mixBytes = sizeof(std::uint32_t);
    if (session.size() < headerBytes + 2 * legacyWords + mixBytes) return {};
    const auto machineBytes = (session.size() - headerBytes - mixBytes) / 2;
    std::uint32_t version;
    std::memcpy(&version, session.data(), sizeof(version));
    if (version != 0x56423833 && version != 0x56423834) return {};

    std::vector<std::uint8_t> old(session.begin(), session.begin() + headerBytes);
    version = 0x56423832;
    std::memcpy(old.data(), &version, sizeof(version));
    for (unsigned m = 0; m < 2; ++m) {
        const auto start = session.begin() + headerBytes + m * machineBytes;
        old.insert(old.end(), start, start + legacyWords);
    }
    return old;
}
