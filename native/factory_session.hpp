#pragma once

#include "factory_playback.hpp"
#include <cstddef>
#include <cstring>
#include <type_traits>

namespace lex480::playback {

struct Session {
    static constexpr std::uint32_t format = 0x56423833;
    static constexpr std::uint32_t previousFormat = 0x56423832;
    std::uint32_t version = format;
    Routing route;
    std::uint32_t legacySelection = 0;
    std::array<std::uint32_t, 2> positions{};
    std::uint32_t dryFlags = 0;
    std::array<std::array<std::uint32_t, parameters.size()>, 2> words{};
    std::uint32_t wetMix = larc::fullWet;
};
static_assert(std::has_unique_object_representations_v<Session>);

inline bool decodeSession(Session& state, const void* bytes, std::size_t size) noexcept {
    constexpr auto previousSize = offsetof(Session, wetMix);
    if (!bytes || (size != sizeof(state) && size != previousSize)) return false;
    std::memcpy(&state, bytes, size);
    if (size == previousSize) {
        if (state.version != Session::previousFormat) return false;
        state.version = Session::format;
        state.wetMix = larc::fullWet;
    }
    return state.version == Session::format;
}

template<typename Unit>
Session saveSession(const Unit& unit) noexcept {
    Session state;
    state.route = unit.routing.load();
    state.legacySelection = static_cast<std::uint32_t>(unit.legacySelection.load());
    state.dryFlags = unit.killDry.load();
    state.wetMix = unit.wetMix.load();
    for (unsigned m = 0; m < state.positions.size(); ++m) {
        const auto token = unit.bank.desired(m);
        state.positions[m] = factory::Bank::index(m, token);
        state.dryFlags |= static_cast<std::uint32_t>(unit.machineDry[m].load()) << (m + 1);
        for (auto id : parameters)
            state.words[m][id] = unit.editedWord(m, id, token);
    }
    return state;
}

template<typename Unit>
bool restoreSession(Unit& unit, const Session& state) {
    if (state.version != Session::format || !state.route.valid() || state.legacySelection > 1 ||
        state.dryFlags > 7 || state.wetMix > larc::fullWet)
        return false;
    for (unsigned m = 0; m < state.positions.size(); ++m) {
        const auto position = state.positions[m];
        if (position >= factory::presets.size()) return false;
        const auto& preset = factory::presets[position];
        if (state.route.mode == Configuration::Legacy && preset.board != m) return false;
        for (auto id : parameters) {
            if (id == program) continue;
            const auto& c = larc::controls[id];
            if (c.board != preset.board || c.family != preset.family || !(preset.faders & (1u << c.index))) continue;
            const auto word = state.words[m][id];
            if (word != larc::invalid && word > c.last
                && (word != c.factoryOnlyWord || preset.words[c.index] != word)) return false;
        }
    }

    for (unsigned m = 0; m < state.positions.size(); ++m) {
        const auto position = state.positions[m];
        if (!factory::available(factory::presets[position])) continue;
        // A restored machine is addressed directly, including an alternate
        // program that used a different slot in the older Single mode.
        unit.selectProgram(position, m, Configuration::Single, false, true, [&unit] { unit.host.notify(); });
        const auto wanted = unit.bank.desired(m);
        if (factory::Bank::index(m, wanted) != position) continue;
        for (auto id : parameters)
            if (id != program && state.words[m][id] != larc::invalid &&
                factory::Bank::hasFader(larc::controls[id], m, wanted))
                unit.setWord(m, id, state.words[m][id], wanted);
    }
    for (unsigned m = 0; m < state.positions.size(); ++m)
        unit.machineDry[m].store((state.dryFlags & (2u << m)) != 0);
    unit.killDry.store((state.dryFlags & 1u) != 0);
    unit.legacySelection.store(state.legacySelection);
    unit.wetMix.store(state.wetMix);
    unit.routing.store(state.route);
    return true;
}

} // namespace lex480::playback
