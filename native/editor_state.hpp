#pragma once
#include "machine_routing.hpp"
#include <array>
#include <cstdint>

namespace lex480 {
// The view reads the published AU state once and formats the visible faders
// locally. This property does not access the engine used by the render thread.
struct EditorState {
    std::uint64_t token;
    std::int32_t preset;
    std::uint32_t killDry;
    std::uint32_t romStatus;
    std::uint32_t romReady;
    std::array<std::uint16_t, 320> words;
    std::uint32_t pitchSteps = UINT32_MAX;
    Routing route;
    std::uint8_t machine = 0;
    bool separateAux = false;
    std::uint8_t wetMix = 100;
};
}
