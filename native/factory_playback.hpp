#pragma once

#include "controller_api.hpp"
#include "larc_parameters.hpp"
#include "machine_routing.hpp"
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
#include <span>
#include <utility>

namespace lex480::playback {
inline constexpr unsigned maxFrames = 512, maxEdits = 16, maxScheduled = 64;
inline constexpr float pcmScale = 1 << 17;
using larc::parameters;
using larc::program;
static_assert(std::atomic<Routing>::is_always_lock_free);

struct ProgramState {
    Lex480Controller* engine = nullptr;
    bool first = true;
    std::uint64_t token = 0;
    std::array<unsigned, larc::controls.size()> applied{};
#ifdef LEX480_FACTORY_REVERBS
    std::array<unsigned, parameters.size()> faderIds{};
    unsigned faderCount = 0;

    std::span<const unsigned> renderFaders() const noexcept { return {faderIds.data(), faderCount}; }
#else
    std::span<const unsigned> renderFaders() const noexcept { return parameters; }
#endif
};
struct ScheduledEdit {
    unsigned offset, parameter, value, machine;
    std::uint64_t token;
};

struct WetOutputMix {
    // At 48 kHz, ramp between positions over 5 ms to avoid a step in the output.
    static constexpr unsigned rampSamples = 240;
    unsigned target = larc::fullWet;
    unsigned remaining = 0;
    float gain = 1.0f;
    float step = 0.0f;
    bool started = false;

    float next(unsigned percent) noexcept {
        if (!started) {
            started = true;
            target = percent;
            gain = static_cast<float>(percent) / larc::fullWet;
        } else if (target != percent) {
            target = percent;
            remaining = rampSamples;
            step = (static_cast<float>(percent) / larc::fullWet - gain) / rampSamples;
        }
        if (remaining && --remaining == 0) gain = static_cast<float>(target) / larc::fullWet;
        else if (remaining) gain += step;
        return gain;
    }
};

template<typename Host>
struct Playback {
    Host host;
    std::array<ProgramState, 2> boards{};
    unsigned active = 0;
    Configuration renderedMode = Configuration::Legacy;
    std::array<std::uint32_t, 2 * maxFrames> pcmIn, routedIn;
    std::array<std::int32_t, 2 * maxFrames> pcmOut, pcmAux;
    std::array<std::int32_t, 2> cascadeAuxDelay{};
    std::array<ScheduledEdit, maxScheduled> scheduled;
    unsigned scheduledCount = 0;
    std::array<std::array<std::atomic<std::uint64_t>, larc::controls.size()>, 2> values{};
    std::atomic<std::uint64_t> legacySelection{0};
    std::atomic<Routing> routing{};
#ifdef LEX480_FACTORY_REVERBS
    factory::Bank bank;
    std::atomic<bool> killDry{false};
    std::atomic<unsigned> wetMix{larc::fullWet};
    std::array<std::uint8_t, maxFrames> wetByFrame{};
    WetOutputMix outputMix;
#ifdef LEX480_PITCH_FADERS
    std::array<std::atomic<std::uint64_t>, 2> pitchDisplay{};
#endif
#if defined(LEX480_PITCH_FADERS) || defined(LEX480_DOPPLER_FADERS)
    std::array<std::atomic<std::uint64_t>, 2> larcActionRequest{};
#endif
#endif
#if defined(LEX480_EXTERNAL_ROM) || defined(LEX480_FACTORY_REVERBS)
    std::array<std::array<float, 2>, 2> dryHistory{};

    std::array<float, 2> delayedDry(float left, float right, Configuration mode) noexcept {
        const auto first = std::exchange(dryHistory[0], {left, right});
        const auto second = std::exchange(dryHistory[1], first);
        return cascaded(mode) ? second : first;
    }
#endif

    unsigned editorMachine(Routing route) const noexcept {
        if (route.mode == Configuration::Legacy) return static_cast<unsigned>(legacySelection.load());
        return dual(route.mode) ? route.focus : 0;
    }
    unsigned editorMachine() const noexcept { return editorMachine(routing.load()); }
    unsigned machineFor(unsigned id, Routing route) const noexcept {
        if (route.mode == Configuration::Legacy && id != program) return larc::controls[id].board;
        return editorMachine(route);
    }
    unsigned machineFor(unsigned id) const noexcept { return machineFor(id, routing.load()); }

    unsigned factoryWord(unsigned machine, unsigned id, std::uint64_t token) const noexcept {
#ifdef LEX480_FACTORY_REVERBS
        const auto& c = larc::controls[id];
        if (id != program && factory::Bank::hasFader(c, machine, token)) {
            const auto position = factory::Bank::index(machine, token);
            // The two resident programs publish the normalized LARC defaults.
            // Their firmware records can contain larger values for the same positions.
            if (position != c.board) return factory::presets[position].words[c.index];
        }
#else
        (void)machine;
        (void)token;
#endif
        return larc::controls[id].factory;
    }
    unsigned factoryWord(unsigned id, std::uint64_t token) const noexcept {
        return factoryWord(machineFor(id), id, token);
    }

    std::uint64_t tokenForMachine(unsigned machine) const noexcept {
#ifdef LEX480_FACTORY_REVERBS
        return bank.desired(machine);
#else
        (void)machine;
        return 0;
#endif
    }
    std::uint64_t tokenFor(unsigned id) const noexcept { return id == program ? 0 : tokenForMachine(machineFor(id)); }

    unsigned editedWord(unsigned machine, unsigned id, std::uint64_t token) const noexcept {
        const auto value = values[machine][id].load(std::memory_order_relaxed);
        return (value >> 17) == token && (value & 0x1ffff) != 0
            ? static_cast<unsigned>((value & 0x1ffff) - 1) : larc::invalid;
    }
    unsigned word(unsigned machine, unsigned id, std::uint64_t token) const noexcept {
        const auto edit = editedWord(machine, id, token);
        return edit != larc::invalid ? edit : factoryWord(machine, id, token);
    }
    unsigned word(unsigned id, std::uint64_t token) const noexcept { return word(machineFor(id), id, token); }
    unsigned word(unsigned id) const noexcept {
        if (id == program) return editorMachine();
        const auto machine = machineFor(id);
        return word(machine, id, tokenForMachine(machine));
    }
    unsigned publicWord(unsigned id) const noexcept {
#ifdef LEX480_FACTORY_REVERBS
        if (id == program) {
            const auto machine = editorMachine();
            return factory::Bank::index(machine, bank.desired(machine));
        }
#endif
        return word(id);
    }

    void resetApplied(unsigned machine) noexcept {
        auto& board = boards[machine];
#ifdef LEX480_FACTORY_REVERBS
        board.faderCount = 0;
        // Keep the original LARC order when several edits enter the queue together.
        for (auto id : parameters) {
            if (id == program || !factory::Bank::hasFader(larc::controls[id], machine, board.token)) continue;
            board.faderIds[board.faderCount++] = id;
            board.applied[id] = factoryWord(machine, id, board.token);
        }
#else
        for (auto id : parameters) board.applied[id] = factoryWord(machine, id, board.token);
#endif
    }

    void clearAudio() noexcept {
        for (auto& b : boards)
            if (b.engine && !b.first) lex480_controller_clear_audio(b.engine);
        scheduledCount = 0;
        cascadeAuxDelay = {};
#if defined(LEX480_EXTERNAL_ROM) || defined(LEX480_FACTORY_REVERBS)
        dryHistory = {};
#endif
#ifdef LEX480_FACTORY_REVERBS
        outputMix = {};
#endif
    }

#ifdef LEX480_FACTORY_REVERBS
    unsigned programDestination(unsigned position, Routing route) const noexcept {
        return route.mode == Configuration::Legacy ? factory::presets[position].board : editorMachine(route);
    }
    template<typename Notify>
    bool selectProgram(unsigned position, bool controlThread, bool resetFactory, Notify notify) {
        if (position >= factory::presets.size()) return false;
        const auto route = routing.load();
        return selectProgram(position, programDestination(position, route), route.mode,
                             controlThread, resetFactory, notify);
    }
    template<typename Notify>
    bool selectProgram(unsigned position, unsigned machine, Configuration mode, bool controlThread,
                       bool resetFactory, Notify notify) {
        return bank.select(position, machine, mode == Configuration::Legacy ? &legacySelection : nullptr,
                           controlThread, resetFactory, notify);
    }

    bool dryKilled() const noexcept { return killDry.load(std::memory_order_relaxed); }
    void setKillDry(bool enabled) noexcept {
        killDry.store(enabled, std::memory_order_relaxed);
    }

#if defined(LEX480_PITCH_FADERS) || defined(LEX480_DOPPLER_FADERS)
    static bool hasLarcAction(unsigned machine, std::uint64_t token) noexcept {
        const auto family = factory::presets[factory::Bank::index(machine, token)].family;
        return family == 0x12 || family == 0x0b;
    }
    bool queueAction() noexcept {
        const auto machine = editorMachine();
        const auto token = bank.desired(machine);
        if (!hasLarcAction(machine, token)) return false;
        larcActionRequest[machine].store(token, std::memory_order_release);
        return true;
    }
#endif
#ifdef LEX480_PITCH_FADERS
    static bool isPitch(unsigned machine, std::uint64_t token) noexcept {
        return factory::presets[factory::Bank::index(machine, token)].family == 0x12;
    }
    std::uint32_t pitchSteps(unsigned machine, std::uint64_t token) const noexcept {
        const auto display = pitchDisplay[machine].load(std::memory_order_relaxed);
        return token && (display >> 18) == token ? display & 0x3ffff : larc::invalid;
    }
#endif
#endif

    bool hasFader(unsigned machine, unsigned id) const noexcept {
        if (!larc::isControl(id)) return false;
#ifdef LEX480_FACTORY_REVERBS
        if (id != program) return factory::Bank::hasFader(larc::controls[id], machine, bank.desired(machine));
#else
        (void)machine;
#endif
        return true;
    }
    bool hasFader(unsigned id) const noexcept { return larc::isControl(id) && hasFader(machineFor(id), id); }

    unsigned listParameters(std::array<std::uint32_t, parameters.size() + 1>& visible) const {
        auto end = std::copy_if(parameters.begin(), parameters.end(), visible.begin(),
                                [&](unsigned id) { return hasFader(id); });
#ifdef LEX480_FACTORY_REVERBS
        *end++ = larc::globalMix;
#endif
        return static_cast<unsigned>(end - visible.begin()) * sizeof(std::uint32_t);
    }

    void setWord(unsigned machine, unsigned id, unsigned value, std::uint64_t token) noexcept {
        const auto tagged = (token << 17) | (value + 1);
        auto& control = values[machine][id];
        auto prior = control.load(std::memory_order_relaxed);
        // Keep writes for an adopted preset ahead of automation for a replaced preset.
        while ((prior >> 17) <= token && !control.compare_exchange_weak(prior, tagged, std::memory_order_relaxed)) {}
    }
};

template<typename Unit>
unsigned parameterWord(const Unit& unit, unsigned machine, unsigned id, float value) noexcept {
#ifdef LEX480_FACTORY_REVERBS
    if (id == program) {
        return value >= 0 && value < factory::presets.size() && value == std::floor(value) &&
                       factory::available(factory::presets[static_cast<unsigned>(value)])
                   ? static_cast<unsigned>(value) : larc::invalid;
    }
    const auto& control = larc::controls[id];
    if (control.factoryOnlyLabel && value == larc::auValue(id, control.factoryOnlyWord) &&
        unit.factoryWord(machine, id, unit.tokenForMachine(machine)) == control.factoryOnlyWord)
        return control.factoryOnlyWord;
#else
    (void)unit;
    (void)machine;
#endif
    return larc::parameterWord(id, value);
}

template<typename Unit>
unsigned parameterWord(const Unit& unit, unsigned id, float value) noexcept {
    return parameterWord(unit, unit.machineFor(id), id, value);
}

template<typename Unit>
larc::DisplayContext machineDisplayContext(const Unit& unit, unsigned machine) noexcept {
    const auto desired = unit.tokenForMachine(machine);
    const auto word = [&](unsigned id) { return unit.word(machine, id, desired); };
    larc::DisplayContext context{word(larc::dco), word(larc::master)};
#ifdef LEX480_HALL_SIZE_CONTROL
    static_assert(larc::controls[45].board == 0 && larc::controls[45].index == 0);
    context.sizeWord = word(45);
#endif
#ifdef LEX480_EXTENDED_REVERBS
    const auto token = desired;
    const auto& preset = factory::presets[factory::Bank::index(machine, token)];
    if (preset.family == 0x67) {
        context.randomSize = word(larc::randomSizeID);
        context.randomMode = word(larc::randomModeID);
    } else if (preset.family == 0x68) {
        context.ambienceSize = word(larc::ambienceSizeID);
    }
#endif
#ifdef LEX480_PITCH_FADERS
    const auto pitchToken = desired;
    if (Unit::isPitch(machine, pitchToken)) {
        for (unsigned i = 0; i < std::size(larc::pitchIDs); ++i)
            context.pitchWords[i] = word(larc::pitchIDs[i]);
        context.pitchSteps = unit.pitchSteps(machine, pitchToken);
    }
#endif
#ifdef LEX480_DOPPLER_FADERS
    const auto dopplerToken = desired;
    if (factory::presets[factory::Bank::index(machine, dopplerToken)].family == 0x0b) {
        context.dopplerSpeed = word(larc::dopplerSpeedID);
        context.dopplerTime = word(larc::dopplerTimeID);
    }
#endif
#ifdef LEX480_MASTERING_LEVELS
    const auto masteringFamily = factory::presets[factory::Bank::index(machine, desired)].family;
    const auto levels = larc::masteringLevel(masteringFamily);
    if (levels.coarse != larc::invalid) {
        context.masteringCoarse = word(levels.coarse);
        context.masteringFine = word(levels.fine);
    }
#ifdef LEX480_PARAMETRIC_EQ
    larc::populateEqContext(context, masteringFamily, word);
#endif
#endif
    return context;
}

template<typename Unit>
larc::DisplayContext displayContext(const Unit& unit) noexcept {
    if (unit.routing.load().mode != Configuration::Legacy) return machineDisplayContext(unit, unit.editorMachine());
    auto context = machineDisplayContext(unit, 0);
    context.delayMaster = unit.word(larc::master);
    return context;
}

template<typename Unit>
double machineTailSeconds(const Unit& unit, unsigned machine) noexcept {
    double seconds = 8;
#ifdef LEX480_FACTORY_REVERBS
    {
        const auto context = machineDisplayContext(unit, machine);
        const auto token = unit.tokenForMachine(machine);
        const auto word = [&](unsigned id) { return unit.word(machine, id, token); };
        const auto& preset = factory::presets[factory::Bank::index(machine, token)];
        const auto family = preset.family;
        if (preset.board == 1) return seconds;
#ifdef LEX480_DOPPLER_FADERS
        if (family == 0x0b) {
            const auto time = larc::dopplerTimeTenths(context.dopplerSpeed, context.dopplerTime);
            // TIME is the midpoint. A level trigger can also wait for preload.
            return std::max(seconds, 1.3 + time / 5.0);
        }
#endif
#ifdef LEX480_EXTENDED_REVERBS
        if (family == 0x67) {
            const auto rt = word(larc::randomRtID);
            if (rt == 64) return std::numeric_limits<double>::infinity();
            const auto midSeconds = context.randomMode < 10 ? larc::randomRtReverbSeconds[context.randomSize][rt] :
                                                             larc::randomRtEffectsSeconds[rt];
            seconds = std::max(seconds, 1.1 + 2.0 * midSeconds * std::max(1.0f, larc::bassRatio[word(larc::randomBassID)]));
            return seconds;
        }
        if (family == 0x68) {
            const auto rt = word(larc::ambienceRtID);
            seconds = std::max(seconds, 1.1 + 2.0 * larc::ambienceRtReverbSeconds[context.ambienceSize][rt]);
            return seconds;
        }
#endif
        if (family != 0) return seconds;
        const auto rt = word(larc::rtMid);
        const auto midSeconds = context.decayMode < 10 ? larc::reverbSeconds[context.sizeWord][rt] :
                                                        larc::effectsSeconds[rt];
        // Two nominal 60 dB decay times cover the 18-bit audio floor.
        // Allow the slower band and the pre-delay/early-reflection path.
        seconds = std::max(seconds, 1.1 + 2.0 * midSeconds * std::max(1.0f, larc::bassRatio[word(14)]));
    }
#else
    (void)unit;
    (void)machine;
#endif
    return seconds;
}

template<typename Unit>
double tailSeconds(const Unit& unit) noexcept {
    const auto mode = unit.routing.load().mode;
    if (!dual(mode)) return machineTailSeconds(unit, unit.editorMachine());
    const auto a = machineTailSeconds(unit, 0), b = machineTailSeconds(unit, 1);
    return cascaded(mode) ? a + b : std::max(a, b);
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
            unit.resetApplied(i);
        }
    }
}
#endif

using Settings = std::array<unsigned, larc::controls.size()>;

template<typename Unit>
bool renderMachine(Unit& unit, unsigned machine, const Settings& settings,
                   const std::uint32_t* input, std::int32_t* out, unsigned count) {
    auto& board = unit.boards[machine];
    std::array<Lex480Edit, maxEdits> edits;
    unsigned editCount = 0;
#if defined(LEX480_FACTORY_REVERBS) && (defined(LEX480_VERB86) || defined(LEX480_PORTABLE_FACTORY))
    const auto number = factory::Bank::programNumber(factory::Bank::index(machine, board.token));
    const bool plate = number >= 31 && number <= 35; // ROM programs 4.1–4.5.
#endif
    const unsigned capacity = std::min(maxEdits, lex480_controller_edit_space(board.engine));
    for (auto id : board.renderFaders()) {
        if (editCount == capacity) break;
        const auto& c = larc::controls[id];
#ifndef LEX480_FACTORY_REVERBS
        if (id == program || c.board != machine) continue;
#endif
        auto value = settings[id];
#if defined(LEX480_FACTORY_REVERBS) && (defined(LEX480_VERB86) || defined(LEX480_PORTABLE_FACTORY))
        // Both words read "ALL EFFECTS", but the 4.x Plate algorithm still
        // passes an undelayed input component at 254. Send the true wet endpoint.
        // Leave the stored word and the initial ROM-applied value intact so
        // preset recall, automation and older project state retain their IDs.
        constexpr unsigned plateMix = 19;
        if (plate && id == plateMix && value == 254) value = 255;
#endif
        if (value != board.applied[id]) {
            edits[editCount++] = {0, c.index, value};
            board.applied[id] = value;
        }
    }
#if defined(LEX480_PITCH_FADERS) || defined(LEX480_DOPPLER_FADERS)
    auto& action = unit.larcActionRequest[machine];
    if (auto request = action.load(std::memory_order_acquire)) {
        if (request != unit.tokenForMachine(machine)) {
            action.compare_exchange_strong(request, 0, std::memory_order_relaxed);
        } else if (Unit::hasLarcAction(machine, board.token) && request == board.token && editCount < capacity &&
                   action.compare_exchange_strong(request, 0, std::memory_order_relaxed)) {
            edits[editCount++] = {0, lex480LarcActionEdit, 1};
        }
    }
#endif
    const unsigned latency = board.first ? 1 : 0;
    if (board.first) out[0] = out[1] = 0;
    const auto written = lex480_controller_render(board.engine, input, out + 2 * latency, count,
                                                  edits.data(), editCount, nullptr);
    if (written != static_cast<int>(count - latency)) return false;
#ifdef LEX480_PITCH_FADERS
    if (Unit::isPitch(machine, board.token)) {
        const auto steps = lex480_controller_pitch_readout(board.engine);
        unit.pitchDisplay[machine].store((board.token << 18) | steps, std::memory_order_relaxed);
    }
#endif
    board.first = false;
    return true;
}

template<typename Unit>
bool renderMachines(Unit& unit, Configuration mode, const std::array<Settings, 2>& settings,
                    unsigned offset, unsigned count) {
    const auto* input = unit.pcmIn.data() + 2 * offset;
    auto* main = unit.pcmOut.data() + 2 * offset;
    auto* aux = unit.pcmAux.data() + 2 * offset;
    if (!dual(mode)) {
        if (!renderMachine(unit, unit.active, settings[unit.active], input, main, count)) return false;
        std::copy_n(main, 2 * count, aux);
        return true;
    }

    auto* routed = unit.routedIn.data();
    const auto monoInput = [&](unsigned channel) {
        for (unsigned i = 0; i < count; ++i) routed[2*i] = routed[2*i+1] = input[2*i+channel];
        return routed;
    };
    const bool mono = mode == Configuration::MonoSplit;
    if (cascaded(mode)) {
        const unsigned first = mode == Configuration::CascadeReverse ? 1 : 0;
        const unsigned second = 1 - first;
        if (!renderMachine(unit, first, settings[first], input, aux, count)) return false;
        // Keep the transfer at the engine's 18-bit PCM boundary, with no second host conversion.
        for (unsigned i = 0; i < 2 * count; ++i) routed[i] = static_cast<std::uint32_t>(aux[i]) & 0x3ffff;
        if (!renderMachine(unit, second, settings[second], routed, main, count)) return false;
        // The host compensates both outputs with one latency value.
        for (unsigned i = 0; i < count; ++i) {
            std::swap(aux[2*i], unit.cascadeAuxDelay[0]);
            std::swap(aux[2*i+1], unit.cascadeAuxDelay[1]);
        }
        return true;
    }
    return renderMachine(unit, 0, settings[0], mono ? monoInput(0) : input, main, count) &&
           renderMachine(unit, 1, settings[1], mono ? monoInput(1) : input, aux, count);
}

template<typename Unit>
bool renderAudio(Unit& unit, unsigned frames, Configuration mode) {
    std::array<Settings, 2> settings{};
    for (unsigned b = 0; b < unit.boards.size(); ++b) {
        const auto& board = unit.boards[b];
        const bool current = board.token == unit.tokenForMachine(b);
        for (auto id : board.renderFaders())
            if (id != program) settings[b][id] = current ? unit.word(b, id, board.token) : board.applied[id];
    }
    if (mode != unit.renderedMode) {
        unit.cascadeAuxDelay = {};
        unit.renderedMode = mode;
    }
    unsigned selected = static_cast<unsigned>(unit.legacySelection.load());
#ifdef LEX480_FACTORY_REVERBS
    auto wetMix = unit.wetMix.load(std::memory_order_relaxed);
#endif
    unsigned next = 0, offset = 0;
    while (offset < frames) {
        while (next < unit.scheduledCount && unit.scheduled[next].offset == offset) {
            const auto& edit = unit.scheduled[next++];
            const auto machine = edit.machine;
#ifdef LEX480_FACTORY_REVERBS
            if (edit.parameter == larc::globalMix) {
                wetMix = edit.value;
                unit.wetMix.store(wetMix, std::memory_order_relaxed);
                continue;
            }
            if (edit.parameter == program) {
                const auto before = unit.bank.desired(machine);
                unit.selectProgram(edit.value, machine, mode, false, false, [&unit] { unit.host.notify(); });
                if (mode == Configuration::Legacy) selected = machine;
                const auto after = unit.bank.desired(machine);
                if (before != after) {
                    for (unsigned j = next; j < unit.scheduledCount; ++j) {
                        auto& later = unit.scheduled[j];
                        if (later.machine != machine) continue;
                        if (later.parameter == program) break;
                        if (later.token == before) later.token = after;
                    }
                }
                continue;
            }
#endif
            if (edit.token != unit.tokenForMachine(machine) || !unit.hasFader(machine, edit.parameter)) continue;
            unit.setWord(machine, edit.parameter, edit.value, edit.token);
            if (edit.token == unit.boards[machine].token) settings[machine][edit.parameter] = edit.value;
        }
        if (mode == Configuration::Single) {
            unit.active = 0;
        } else if (mode == Configuration::Legacy && unit.active != selected &&
                   unit.boards[selected].token == unit.tokenForMachine(selected)) {
            if (!unit.boards[unit.active].first) lex480_controller_clear_audio(unit.boards[unit.active].engine);
            unit.active = selected;
        }
        const unsigned end = next < unit.scheduledCount ? std::min(frames, unit.scheduled[next].offset) : frames;
#ifdef LEX480_FACTORY_REVERBS
        std::fill(unit.wetByFrame.begin() + offset, unit.wetByFrame.begin() + end, static_cast<std::uint8_t>(wetMix));
#endif
        if (!renderMachines(unit, mode, settings, offset, end - offset)) {
            unit.scheduledCount = 0;
            return false;
        }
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

inline float monitorSample(std::int32_t main, std::int32_t aux, Routing route, bool hasAuxBus) noexcept {
    if (hasAuxBus || !dual(route.mode)) return main / pcmScale;
    if (route.monitor == Monitor::Aux) return aux / pcmScale;
    if (route.monitor == Monitor::Mix && split(route.mode)) return (main + aux) / (2 * pcmScale);
    return main / pcmScale;
}

#ifdef LEX480_FACTORY_REVERBS
struct OutputFrame {
    std::array<float, 2> main, aux;
};

template<typename Unit>
OutputFrame mixOutput(Unit& unit, Routing route, bool hasAuxBus, bool killDry, unsigned index,
                      float left, float right, bool bypass = false) noexcept {
    auto dry = unit.delayedDry(left, right, route.mode);
    const auto wet = unit.outputMix.next(unit.wetByFrame[index]);
    if (bypass) return {dry, dry};
    if (killDry) dry = {};
    if (wet == 0.0f) return {dry, dry};
    const auto blend = [wet](float direct, float effect) {
        return wet == 1.0f ? effect : direct * (1.0f - wet) + effect * wet;
    };
    OutputFrame result;
    for (unsigned c = 0; c < 2; ++c) {
        const auto i = 2 * index + c;
        const auto main = unit.pcmOut[i], aux = unit.pcmAux[i];
        result.main[c] = blend(dry[c], monitorSample(main, aux, route, hasAuxBus));
        result.aux[c] = hasAuxBus ? blend(dry[c], aux / pcmScale) : 0.0f;
    }
    return result;
}
#endif

} // namespace lex480::playback
