#pragma once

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
static_assert(presets.size() <= 256);
}

#include "factory_bank.hpp"
