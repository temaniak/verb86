#pragma once

#include "factory_availability.hpp"

#include <array>
#include <cstdint>

namespace factory {
struct FactoryIdentity { std::int32_t number; const char* title; };
struct Preset {
    FactoryIdentity identity;
    unsigned board, family, faders;
    std::array<unsigned, 25> words;
};
#include "firmware-presets.inc"

inline bool available(const Preset& preset) noexcept {
    return publishedFactoryNumber(preset.identity.number);
}
static_assert(presets.size() <= 256);
}

#include "factory_bank.hpp"
