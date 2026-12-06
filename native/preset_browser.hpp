#pragma once

#include <AudioToolbox/AudioToolbox.h>
#include "editor_state.hpp"

namespace lex480 {
constexpr AudioUnitPropertyID killDryProperty = 0x4c343844; // L48D
constexpr AudioUnitPropertyID editorStateProperty = 0x4c343853; // L48S
constexpr AudioUnitPropertyID romSourceProperty = 0x4c343852; // L48R
constexpr AudioUnitPropertyID routingProperty = 0x4c343843; // L48C
constexpr AudioUnitPropertyID larcActionProperty = 0x4c343850; // L48P

}
