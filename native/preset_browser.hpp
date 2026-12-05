#pragma once

#include <AudioToolbox/AudioToolbox.h>
#include <array>
#include <cstdint>

namespace lex480 {
constexpr AudioUnitPropertyID killDryProperty = 0x4c343844; // L48D
constexpr AudioUnitPropertyID editorStateProperty = 0x4c343853; // L48S
constexpr AudioUnitPropertyID romSourceProperty = 0x4c343852; // L48R
constexpr AudioUnitPropertyID larcActionProperty = 0x4c343850; // L48P

// The view reads the published AU state once and formats the visible faders
// locally. This property does not access the engine used by the render thread.
struct EditorState {
    std::uint64_t token;
    SInt32 preset;
    UInt32 killDry;
    UInt32 romStatus;
    UInt32 romReady;
    std::array<UInt16, 256> words;
    UInt32 pitchSteps = UINT32_MAX;
};
}
