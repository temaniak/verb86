#pragma once

#include "controller_api.hpp"
#include "larc_parameters.hpp"
#ifdef LEX480_FACTORY_REVERBS
#ifdef LEX480_PORTABLE_FACTORY
#include "portable_factory.hpp"
#else
#include "factory_reverbs.hpp"
#endif
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>

namespace lex480::playback {
inline constexpr unsigned maxFrames = 512, maxEdits = 16, maxScheduled = 64;
inline constexpr float pcmScale = 1 << 17;
using larc::parameters;
using larc::program;

struct ProgramState {
    Lex480Controller* engine = nullptr;
    bool first = true;
    std::uint64_t token = 0;
};
struct ScheduledEdit {
    unsigned offset, parameter, value;
    std::uint64_t token;
};

template<typename Host>
struct Playback {
    Host host;
    std::array<ProgramState, 2> boards{};
    unsigned active = 0;
    std::array<std::uint32_t, 2 * maxFrames> pcmIn;
    std::array<std::int32_t, 2 * maxFrames> pcmOut;
    std::array<ScheduledEdit, maxScheduled> scheduled;
    unsigned scheduledCount = 0;
    std::array<std::atomic<std::uint64_t>, parameters.size()> values{};
    std::array<unsigned, parameters.size()> applied{};
#ifdef LEX480_FACTORY_REVERBS
    factory::Bank bank;
    std::atomic<bool> killDry{false};
#ifdef LEX480_PITCH_FADERS
    std::atomic<std::uint64_t> pitchDisplay{0};
#endif
#if defined(LEX480_PITCH_FADERS) || defined(LEX480_DOPPLER_FADERS)
    std::atomic<std::uint64_t> larcActionRequest{0};
#endif
#endif
#ifdef LEX480_EXTERNAL_ROM
    std::array<float, 2> dryHistory{};
#endif
    Playback() {
        for (auto id : parameters) values[id].store(larc::controls[id].factory, std::memory_order_relaxed);
    }

    unsigned factoryWord(unsigned id, std::uint64_t token) const noexcept {
#ifdef LEX480_FACTORY_REVERBS
        const auto& c = larc::controls[id];
        if (token && c.board < boards.size() && factory::Bank::hasFader(c, token)) {
            return factory::presets[factory::Bank::index(c.board, token)].words[c.index];
        }
#else
        (void)token;
#endif
        return larc::controls[id].factory;
    }

    std::uint64_t tokenFor(unsigned id) const noexcept {
#ifdef LEX480_FACTORY_REVERBS
        if (id != program) return bank.desired(larc::controls[id].board);
#else
        (void)id;
#endif
        return 0;
    }

    unsigned word(unsigned id, std::uint64_t token) const noexcept {
        const auto value = values[id].load(std::memory_order_relaxed);
        return value >> 16 == token ? value & 0xffff : factoryWord(id, token);
    }
    unsigned word(unsigned id) const noexcept { return word(id, tokenFor(id)); }
    unsigned publicWord(unsigned id) const noexcept {
#ifdef LEX480_FACTORY_REVERBS
        if (id == program) {
            const auto board = word(program);
            return factory::Bank::index(board, bank.desired(board));
        }
#endif
        return word(id);
    }
#ifdef LEX480_FACTORY_REVERBS
#if defined(LEX480_PITCH_FADERS) || defined(LEX480_DOPPLER_FADERS)
    static bool hasLarcAction(unsigned board, std::uint64_t token) noexcept {
        const auto family = factory::presets[factory::Bank::index(board, token)].family;
        return family == 0x12 || family == 0x0b;
    }
#endif
#ifdef LEX480_PITCH_FADERS
    static bool isPitch(unsigned board, std::uint64_t token) noexcept {
        return board == 0 && factory::presets[factory::Bank::index(0, token)].family == 0x12;
    }

    std::uint32_t pitchSteps(std::uint64_t token) const noexcept {
        const auto display = pitchDisplay.load(std::memory_order_relaxed);
        return token && (display >> 18) == token ? display & 0x3ffff : larc::invalid;
    }
#endif
#endif
    bool hasFader(unsigned id) const noexcept {
        if (id >= parameters.size()) return false;
#ifdef LEX480_FACTORY_REVERBS
        if (id != program) {
            const auto& c = larc::controls[id];
            return factory::Bank::hasFader(c, bank.desired(c.board));
        }
#endif
        return true;
    }

    unsigned listFaders(std::array<std::uint32_t, parameters.size()>& visible) const {
#ifdef LEX480_FACTORY_REVERBS
        const std::array tokens{bank.desired(0), bank.desired(1)};
        const auto end = std::copy_if(parameters.begin(), parameters.end(), visible.begin(), [&](unsigned id) {
            const auto& c = larc::controls[id];
            return id == program || factory::Bank::hasFader(c, tokens[c.board]);
        });
        return static_cast<unsigned>(end-visible.begin()) * sizeof(std::uint32_t);
#else
        visible = parameters;
        return sizeof(parameters);
#endif
    }
    void setWord(unsigned id, unsigned value, std::uint64_t token) noexcept {
        const auto tagged = (token << 16) | value;
        auto prior = values[id].load(std::memory_order_relaxed);
        // A scheduled edit for a retired board cannot replace an edit for
        // the newer preset while its property setter is publishing it.
        while ((prior >> 16) <= token && !values[id].compare_exchange_weak(prior, tagged, std::memory_order_relaxed)) {}
    }
};


template<typename Unit>
unsigned parameterWord(const Unit& unit, unsigned id, float value) noexcept {
#ifdef LEX480_FACTORY_REVERBS
    if (id == program) {
        return value >= 0 && value < factory::presets.size() && value == std::floor(value) &&
                       factory::available(factory::presets[static_cast<unsigned>(value)])
                   ? static_cast<unsigned>(value) : larc::invalid;
    }
    const auto& control = larc::controls[id];
    if (control.factoryOnlyLabel && value == larc::auValue(id, control.factoryOnlyWord) &&
        unit.factoryWord(id, unit.tokenFor(id)) == control.factoryOnlyWord)
        return control.factoryOnlyWord;
#else
    (void)unit;
#endif
    return larc::parameterWord(id, value);
}

template<typename Unit>
larc::DisplayContext displayContext(const Unit& unit) noexcept {
    larc::DisplayContext context{unit.word(larc::dco), unit.word(larc::master)};
#ifdef LEX480_HALL_SIZE_CONTROL
    static_assert(larc::controls[45].board == 0 && larc::controls[45].index == 0);
    context.sizeWord = unit.word(45);
#endif
#ifdef LEX480_EXTENDED_REVERBS
    const auto token = unit.bank.desired(0);
    const auto& preset = factory::presets[factory::Bank::index(0, token)];
    if (preset.family == 0x67) {
        context.randomSize = unit.word(larc::randomSizeID, token);
        context.randomMode = unit.word(larc::randomModeID, token);
    } else if (preset.family == 0x68) {
        context.ambienceSize = unit.word(larc::ambienceSizeID, token);
    }
#endif
#ifdef LEX480_PITCH_FADERS
    const auto pitchToken = unit.bank.desired(0);
    if (Unit::isPitch(0, pitchToken)) {
        for (unsigned i = 0; i < std::size(larc::pitchIDs); ++i)
            context.pitchWords[i] = unit.word(larc::pitchIDs[i], pitchToken);
        context.pitchSteps = unit.pitchSteps(pitchToken);
    }
#endif
#ifdef LEX480_DOPPLER_FADERS
    const auto dopplerToken = unit.bank.desired(0);
    if (factory::presets[factory::Bank::index(0, dopplerToken)].family == 0x0b) {
        context.dopplerSpeed = unit.word(larc::dopplerSpeedID, dopplerToken);
        context.dopplerTime = unit.word(larc::dopplerTimeID, dopplerToken);
    }
#endif
#ifdef LEX480_MASTERING_LEVELS
    const auto masteringToken = unit.bank.desired(0);
    const auto levels = larc::masteringLevel(factory::presets[factory::Bank::index(0, masteringToken)].family);
    if (levels.coarse != larc::invalid) {
        context.masteringCoarse = unit.word(levels.coarse, masteringToken);
        context.masteringFine = unit.word(levels.fine, masteringToken);
    }
#endif
    return context;
}

template<typename Unit>
double tailSeconds(const Unit& unit) noexcept {
    double seconds = 8;
#ifdef LEX480_FACTORY_REVERBS
    if (unit.word(program) == 0) {
        const auto context = displayContext(unit);
        const auto token = unit.bank.desired(0);
        const auto family = factory::presets[factory::Bank::index(0, token)].family;
#ifdef LEX480_DOPPLER_FADERS
        if (family == 0x0b) {
            const auto time = larc::dopplerTimeTenths(context.dopplerSpeed, context.dopplerTime);
            // TIME is the midpoint. A level trigger can also wait for preload.
            return std::max(seconds, 1.3 + time / 5.0);
        }
#endif
#ifdef LEX480_EXTENDED_REVERBS
        if (family == 0x67) {
            const auto rt = unit.word(larc::randomRtID, token);
            if (rt == 64) return std::numeric_limits<double>::infinity();
            const auto midSeconds = context.randomMode < 10 ? larc::randomRtReverbSeconds[context.randomSize][rt] :
                                                             larc::randomRtEffectsSeconds[rt];
            seconds = std::max(seconds, 1.1 + 2.0 * midSeconds * std::max(1.0f, larc::bassRatio[unit.word(larc::randomBassID, token)]));
            return seconds;
        }
        if (family == 0x68) {
            const auto rt = unit.word(larc::ambienceRtID, token);
            seconds = std::max(seconds, 1.1 + 2.0 * larc::ambienceRtReverbSeconds[context.ambienceSize][rt]);
            return seconds;
        }
#endif
        if (family != 0) return seconds;
        const auto rt = unit.word(larc::rtMid);
        const auto midSeconds = context.decayMode < 10 ? larc::reverbSeconds[context.sizeWord][rt] :
                                                        larc::effectsSeconds[rt];
        // Two nominal 60 dB decay times cover the 18-bit audio floor.
        // Allow the slower band and the pre-delay/early-reflection path.
        seconds = std::max(seconds, 1.1 + 2.0 * midSeconds * std::max(1.0f, larc::bassRatio[unit.word(14)]));
    }
#else
    (void)unit;
#endif
    return seconds;
}

inline std::uint32_t pcm(float sample) noexcept {
    if (!std::isfinite(sample)) return 0;
    const auto value = std::lround(std::clamp(sample, -1.0f, 1.0f) * pcmScale);
    return static_cast<std::uint32_t>(std::min(value, long{131071})) & 0x3ffff;
}

#ifdef LEX480_FACTORY_REVERBS
template<typename Unit>
void adoptPrograms(Unit& unit) noexcept {
    for (unsigned i = 0; i < unit.boards.size(); ++i) {
        auto& board = unit.boards[i];
        if (unit.bank.adopt(i, board.engine, board.token)) {
            board.first = true;
            for (auto id : parameters)
                if (larc::controls[id].board == i) unit.applied[id] = unit.factoryWord(id, board.token);
        }
    }
}
#endif

template<typename Unit>
bool renderAudio(Unit& unit, unsigned frames) {
    std::array<unsigned, parameters.size()> settings;
    const auto renderToken = [&](unsigned id) -> std::uint64_t {
        return id == program ? 0 : unit.boards[larc::controls[id].board].token;
    };
    for (const auto id : parameters) {
        const auto token = renderToken(id);
        settings[id] = token == unit.tokenFor(id) ? unit.word(id, token) : unit.applied[id];
    }
    unsigned next = 0, offset = 0;
    while (offset < frames) {
        while (next < unit.scheduledCount && unit.scheduled[next].offset == offset) {
            const auto& edit = unit.scheduled[next++];
#ifdef LEX480_FACTORY_REVERBS
            if (edit.parameter == program) {
                const auto group = factory::presets[edit.value].board;
                const auto before = unit.bank.desired(group);
                unit.bank.select(edit.value, unit.values[program], false, false, [&unit] { unit.host.notify(); });
                settings[program] = group;
                const auto after = unit.bank.desired(group);
                // Later faders in this scheduled sequence target the new
                // preset, including edits that land before its first block.
                if (before != after) {
                    for (unsigned j = next; j < unit.scheduledCount; ++j) {
                        auto& later = unit.scheduled[j];
                        if (later.parameter == program && factory::presets[later.value].board == group) break;
                        if (larc::controls[later.parameter].board == group && later.token == before)
                            later.token = after;
                    }
                }
                continue;
            }
#endif
            if (edit.token != unit.tokenFor(edit.parameter) || !unit.hasFader(edit.parameter)) continue;
            unit.setWord(edit.parameter, edit.value, edit.token);
            if (edit.token == renderToken(edit.parameter)) settings[edit.parameter] = edit.value;
        }
        const auto nextBoard = settings[program];
        if (unit.active != nextBoard
#ifdef LEX480_FACTORY_REVERBS
            && unit.boards[nextBoard].token == unit.bank.desired(nextBoard)
#endif
        ) {
            auto& outgoing = unit.boards[unit.active];
            if (!outgoing.first) lex480_controller_clear_audio(outgoing.engine);
            unit.active = nextBoard;
        }
        auto& board = unit.boards[unit.active];
        std::array<Lex480Edit, maxEdits> edits;
        unsigned editCount = 0;
        const unsigned capacity = std::min(maxEdits, lex480_controller_edit_space(board.engine));
#ifdef LEX480_FACTORY_REVERBS
        const bool killDry = unit.killDry.load(std::memory_order_relaxed);
#endif
        for (auto id : parameters) {
            const auto& c = larc::controls[id];
            if (c.board != unit.active || editCount == capacity) continue;
            auto value = settings[id];
#ifdef LEX480_FACTORY_REVERBS
            // Override by sending the native MIX word or the two native DRY
            // levels. The AU faders retain the user's requested values.
            if (killDry) {
                if (larc::wetDryMix(c)) value = c.last;
                if (c.board == 1 && c.index <= 1) value = 0;
            }
#endif
            if (value != unit.applied[id]) {
#ifdef LEX480_FACTORY_REVERBS
                if (!factory::Bank::hasFader(c, board.token)) continue;
#endif
                edits[editCount++] = {0, c.index, value};
                unit.applied[id] = value;
            }
        }
#if defined(LEX480_PITCH_FADERS) || defined(LEX480_DOPPLER_FADERS)
        if (auto request = unit.larcActionRequest.load(std::memory_order_acquire)) {
            if (request != unit.bank.desired(0) || nextBoard != 0) {
                unit.larcActionRequest.compare_exchange_strong(request, 0, std::memory_order_relaxed);
            } else if (Unit::hasLarcAction(unit.active, board.token) && request == board.token && editCount < capacity &&
                       unit.larcActionRequest.compare_exchange_strong(request, 0, std::memory_order_relaxed)) {
                edits[editCount++] = {0, lex480LarcActionEdit, 1};
            }
        }
#endif
        const unsigned end = next < unit.scheduledCount ? std::min(frames, unit.scheduled[next].offset) : frames;
        const unsigned count = end - offset;
        const unsigned latency = board.first ? 1 : 0;
        auto* out = unit.pcmOut.data() + 2 * offset;
        if (board.first) out[0] = out[1] = 0;
        const auto written = lex480_controller_render(board.engine, unit.pcmIn.data() + 2 * offset,
            out + 2 * latency, count, edits.data(), editCount, nullptr);
        if (written != static_cast<int>(count - latency)) {
            unit.scheduledCount = 0;
            return false;
        }
#ifdef LEX480_PITCH_FADERS
        if (Unit::isPitch(unit.active, board.token)) {
            const auto steps = lex480_controller_pitch_readout(board.engine);
            unit.pitchDisplay.store((board.token << 18) | steps, std::memory_order_relaxed);
        }
#endif
        board.first = false;
        offset = end;
    }
    // A host may pull a shorter slice than MaximumFramesPerSlice.
    for (unsigned i = next; i < unit.scheduledCount; ++i) {
        auto edit = unit.scheduled[i];
        edit.offset -= frames;
        unit.scheduled[i - next] = edit;
    }
    unit.scheduledCount -= next;
    return true;
}

} // namespace lex480::playback
