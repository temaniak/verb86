#pragma once

#ifndef LEX480_PORTABLE_FACTORY
#include <AudioToolbox/AudioToolbox.h>
#endif
#include "parametric_eq_limits.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <span>
#include <string_view>

namespace larc {

#ifdef LEX480_PORTABLE_FACTORY
enum class ParameterUnit { Generic, Indexed, Percent, Seconds, SampleFrames, Milliseconds, Ratio };
#else
using ParameterUnit = AudioUnitParameterUnit;
#endif

constexpr std::uint32_t program = 1, rtMid = 3, spread = 5, dco = 18, master = 44;
constexpr unsigned invalid = UINT32_MAX;
enum class Scale { Index, Time, FineTime, Delay, RtMid, Feedback, Bass, Master };

struct Control {
    const char* name;
    unsigned board, index, last, factory;
    ParameterUnit unit;
    Scale scale;
    std::span<const char* const> labels;
    unsigned family = 0;
    unsigned factoryOnlyWord = invalid;
    const char* factoryOnlyLabel = nullptr;
};
struct MasteringLevel { unsigned family, coarse, fine; };
struct ParametricEqParameters { unsigned family; std::array<unsigned, 18> ids; };
#ifdef LEX480_PORTABLE_FACTORY
#include "firmware-scales.inc"
constexpr auto milliseconds = ParameterUnit::Milliseconds;
#else
#include "larc-scales.inc"
constexpr auto milliseconds = kAudioUnitParameterUnit_Milliseconds;
#endif

#ifdef LEX480_MASTERING_LEVELS
constexpr MasteringLevel masteringLevel(unsigned family) noexcept {
    for (const auto& pair : masteringLevelIDs) {
        if (pair.family == family) return pair;
    }
    return {0, invalid, invalid};
}

constexpr unsigned otherMasteringLevel(unsigned id) noexcept {
    if (id >= std::size(controls)) return invalid;
    const auto pair = masteringLevel(controls[id].family);
    if (id == pair.coarse) return pair.fine;
    if (id == pair.fine) return pair.coarse;
    return invalid;
}
#endif

constexpr bool isControl(unsigned id) noexcept {
    return id < controls.size() && controls[id].name != nullptr;
}

#ifdef LEX480_PARAMETRIC_EQ
inline constexpr unsigned legacyControlCount = eqSpecialBase;
#else
inline constexpr unsigned legacyControlCount = controls.size();
#endif
inline constexpr unsigned killDryID = legacyControlCount;
inline constexpr unsigned actionID = killDryID + 1;
inline constexpr unsigned globalMix = killDryID + 2;
inline constexpr unsigned fullWet = 100;
inline constexpr char globalMixName[] = "Global Dry/Wet";

inline unsigned wetMixWord(float percent) noexcept {
    return percent >= 0.0f && percent <= fullWet ? static_cast<unsigned>(percent + 0.5f) : invalid;
}

inline unsigned wetMixFromText(std::string_view text) noexcept {
    while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
    while (!text.empty() && text.back() == ' ') text.remove_suffix(1);
    if (!text.empty() && text.back() == '%') text.remove_suffix(1);
    while (!text.empty() && text.back() == ' ') text.remove_suffix(1);
    if (text.empty() || text.size() > 3) return invalid;
    unsigned percent = 0;
    for (const char digit : text) {
        if (digit < '0' || digit > '9') return invalid;
        percent = percent * 10 + static_cast<unsigned>(digit - '0');
    }
    return percent <= fullWet ? percent : invalid;
}

constexpr bool wetDryMix(const Control& control) noexcept {
    if (control.board != 0) return false;
    switch (control.family) {
    case 0: case 0x67: case 0x68: return control.index == 1;
    case 0x05: return control.index == 9;
    case 0x12: return control.index == 4;
    case 0x25: return control.index == 6;
    default: return false;
    }
}

constexpr unsigned delayHundredths(unsigned word, unsigned masterWord) noexcept {
    const unsigned tap = std::min(16363u, word * (masterWord + 50) / 100);
    return tap * 832 / 100;
}

// Public automation coordinates are stable across changes to another fader.
// The displayed value includes the current multiplier or decay mode.
inline float auValue(unsigned id, unsigned word) noexcept {
    const auto& control = controls[id];
    if (word == control.factoryOnlyWord) return static_cast<float>(control.last + 1);
    switch (control.scale) {
    case Scale::Index: return static_cast<float>(word);
    case Scale::Time: return 2.0f * word;
    case Scale::FineTime: return (word * 832 / 100) / 100.0f;
    case Scale::Delay: return delayHundredths(word, 50) / 100.0f;
    case Scale::RtMid: return rtSeconds[word];
    case Scale::Feedback: return static_cast<float>(word) - 99;
    case Scale::Bass: return bassRatio[word];
    case Scale::Master: return (word + 50) / 100.0f;
    }
}

inline unsigned parameterWord(unsigned id, float value) noexcept {
    const auto& c = controls[id];
    if (!std::isfinite(value) || value < auValue(id, 0) || value > auValue(id, c.last)) return invalid;
    switch (c.scale) {
    case Scale::Index: return id == program && value != 0 && value != 1 ? invalid : std::lround(value);
    case Scale::Time: return std::lround(value / 2);
    case Scale::Feedback: return std::lround(value + 99);
    case Scale::Master: return std::lround(value * 100) - 50;
    case Scale::RtMid:
    case Scale::Bass:
    case Scale::FineTime:
    case Scale::Delay: {
        unsigned lo = 0, hi = c.last;
        while (lo < hi) {
            const unsigned mid = lo + (hi - lo) / 2;
            if (auValue(id, mid) < value) lo = mid + 1;
            else hi = mid;
        }
        return lo && value - auValue(id, lo-1) < auValue(id, lo) - value ? lo-1 : lo;
    }
    }
}

struct DisplayContext {
    unsigned decayMode, delayMaster, sizeWord = 30;
#ifdef LEX480_EXTENDED_REVERBS
    unsigned randomSize = 0, randomMode = 0, ambienceSize = 0;
#endif
#ifdef LEX480_PITCH_FADERS
    std::array<unsigned, 6> pitchWords{12, 256, 32, 12, 256, 32};
    std::uint32_t pitchSteps = invalid;
#endif
#ifdef LEX480_DOPPLER_FADERS
    unsigned dopplerSpeed = 0, dopplerTime = 0;
#endif
#ifdef LEX480_MASTERING_LEVELS
    unsigned masteringCoarse = 0, masteringFine = 0;
#endif
#ifdef LEX480_PARAMETRIC_EQ
    unsigned eqFamily = 0;
    std::array<unsigned, 18> eqWords{};
#endif
};

#ifdef LEX480_PARAMETRIC_EQ
constexpr const ParametricEqParameters* parametricEq(unsigned family) noexcept {
    for (const auto& eq : parametricEqIDs) {
        if (eq.family == family) return &eq;
    }
    return nullptr;
}

template<typename Word>
void populateEqContext(DisplayContext& context, unsigned family, Word word) noexcept {
    const auto* eq = parametricEq(family);
    if (!eq) return;
    context.eqFamily = family;
    for (unsigned i = 0; i < eq->ids.size(); ++i) {
        const auto id = eq->ids[i];
        if (id != invalid) context.eqWords[i] = word(id);
    }
}

inline const char* eqLabel(unsigned index, unsigned word, DisplayContext context, char (&out)[32]) noexcept {
    context.eqWords[index] = word;
    const auto& words = context.eqWords;
    const bool fineOnly = index >= 15;
    const auto band = fineOnly ? 2 * (index - 15) : index < 4 ? index : (index - 4) / 2;
    if (!fineOnly && context.eqFamily == 0x32 && band >= 2 && words[17] != 0) return "USE LEFT";

    const bool highBand = band % 2;
    const auto frequency = words[band];
    const auto fine = highBand ? 0u : words[15 + band / 2];
    const auto quality = words[4 + 2 * band];
    const auto gain = words[5 + 2 * band];
    std::array<char, 12> field{};
    std::copy_n(eqFrequencyFields[frequency] + 4 * fine, 4, field.begin());
    if (!fineOnly) {
        std::copy_n(eqQFields[highBand] + 3 * quality, 3, field.begin() + 4);
        const auto level = std::max(gain, lex480::eqMinimumGain(frequency, quality, highBand));
        const auto range = quality < 15 ? 0u : quality - 14;
        std::copy_n(eqGainFields[range] + 5 * level, 5, field.begin() + 7);
    }

    auto* next = out;
    bool space = false;
    for (unsigned i = 0, length = fineOnly ? 4u : field.size(); i < length; ++i) {
        if (field[i] == ' ') {
            space = next != out;
            continue;
        }
        if (space) *next++ = ' ';
        *next++ = field[i];
        space = false;
    }
    *next = '\0';
    return out;
}
#endif

#ifdef LEX480_DOPPLER_FADERS
constexpr unsigned dopplerTimeTenths(unsigned speed, unsigned time) noexcept {
    return std::min(2 * time + 4, (0xda700 / std::max(1u, speed) - 0xda7) / 0x100);
}
#endif

#ifdef LEX480_PITCH_FADERS
inline bool pitchFader(unsigned id) noexcept {
    const auto& c = controls[id];
    return c.family == 0x12 && c.index >= 6 && c.index <= 11;
}

inline const char* pitchLabel(unsigned index, unsigned word, const DisplayContext& context) noexcept {
    const unsigned channel = index / 3;
    const unsigned fader = index % 3;
    if (context.pitchSteps != invalid && word == context.pitchWords[index]) {
        const auto step = (context.pitchSteps >> (9 * channel)) & 511;
        if (*pitchStepLabels[step]) return pitchStepLabels[step];
    }
    if (fader == 1) return pitchStepLabels[pitchGlideSteps[word]];
    const auto base = 3 * channel;
    const auto interval = fader == 0 ? word : context.pitchWords[base];
    const auto fine = fader == 2 ? word : context.pitchWords[base + 2];
    return pitchStepLabels[pitchIntervalSteps[interval][fine]];
}
#endif

constexpr bool sizeControl(unsigned id) noexcept {
#ifdef LEX480_HALL_SIZE_CONTROL
    return id == 45;
#else
    (void)id;
    return false;
#endif
}

inline const char* label(unsigned id, unsigned word, DisplayContext context, char (&buffer)[32]) noexcept {
    if (word == controls[id].factoryOnlyWord) return controls[id].factoryOnlyLabel;
#ifdef LEX480_PARAMETRIC_EQ
    const auto& eqControl = controls[id];
    const auto index = eqControl.index;
    if ((index < 12 || index == 15 || index == 16) && parametricEq(eqControl.family)) {
        if (context.eqFamily != eqControl.family)
            populateEqContext(context, eqControl.family, [](unsigned fader) { return controls[fader].factory; });
        return eqLabel(index, word, context, buffer);
    }
#endif
#ifdef LEX480_MASTERING_LEVELS
    const auto levels = masteringLevel(controls[id].family);
    if (id == levels.coarse) return masteringLevelCaptions[word + context.masteringFine];
    if (id == levels.fine) return masteringLevelCaptions[context.masteringCoarse + word];
#endif
#ifdef LEX480_DOPPLER_FADERS
    if (id == dopplerTimeID || id == dopplerDistanceID) {
        const auto time = dopplerTimeTenths(context.dopplerSpeed, id == dopplerTimeID ? word : context.dopplerTime);
        const auto tenths = id == dopplerTimeID ? time : (word + 2) * time * 0xd19 / 0x4f10;
        std::snprintf(buffer, sizeof(buffer), "%u.%u %s", tenths / 10, tenths % 10,
                      id == dopplerTimeID ? "SEC" : "METERS");
        return buffer;
    }
#endif
#ifdef LEX480_PITCH_FADERS
    if (pitchFader(id)) return pitchLabel(controls[id].index - 6, word, context);
#endif
#ifdef LEX480_EXTENDED_REVERBS
    if (id == randomRtID) return context.randomMode >= 10 ? randomRtEffects[word] : randomRtReverb[context.randomSize][word];
    if (id == randomSpreadID) return context.randomMode >= 10 ? randomSpreadEffects[word] : randomSpreadReverb[context.randomSize][word];
    if (id == ambienceRtID) return ambienceRtReverb[context.ambienceSize][word];
#endif
    if (context.decayMode >= 10) {
        if (id == rtMid) return effectsRt[word];
        if (id == spread) return effectsSpread[word];
    }
#ifdef LEX480_HALL_SIZE_CONTROL
    else {
        if (id == rtMid) return sizeRt[context.sizeWord][word];
        if (id == spread) return sizeSpread[context.sizeWord][word];
    }
#endif
    if (controls[id].scale == Scale::Delay) {
        const auto v = delayHundredths(word, context.delayMaster);
        std::snprintf(buffer, sizeof(buffer), "%u.%02u MS", v / 100, v % 100);
        return buffer;
    }
    return controls[id].labels[word];
}

inline bool sameLabel(std::string_view a, std::string_view b) noexcept {
    auto next = [](std::string_view& text) {
        while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
        if (text.empty()) return '\0';
        const char c = text.front();
        text.remove_prefix(1);
        return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
    };
    for (;;) {
        const char x = next(a), y = next(b);
        if (x != y) return false;
        if (!x) return true;
    }
}

// Read the ROM's decimal millisecond label without float rounding.
inline unsigned parseMilliseconds(std::string_view text) noexcept {
    while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
    auto digit = [](char c) { return c >= '0' && c <= '9'; };
    if (text.empty() || !digit(text.front())) return invalid;
    unsigned whole = 0;
    while (!text.empty() && digit(text.front())) {
        whole = whole * 10 + (text.front() - '0');
        if (whole > 1362) return invalid;
        text.remove_prefix(1);
    }
    unsigned cents = 100 * whole;
    if (!text.empty() && text.front() == '.') {
        text.remove_prefix(1);
        for (unsigned place : {10u, 1u}) {
            if (text.empty() || !digit(text.front())) break;
            cents += place * (text.front() - '0');
            text.remove_prefix(1);
        }
    }
    return sameLabel(text, "") || sameLabel(text, "MS") ? cents : invalid;
}

// Called only by the UI string property. Preserve the current word when
// multiple positions share a printed label (mix, pan, filters, scaled delay).
inline unsigned wordFromLabel(unsigned id, std::string_view text, unsigned current, DisplayContext context) noexcept {
    char buffer[32];
    if (sameLabel(text, label(id, current, context, buffer))) return current;
    const auto& c = controls[id];
    if (c.scale == Scale::Delay) {
        const unsigned target = parseMilliseconds(text);
        if (target == delayHundredths(current, context.delayMaster)) return current;
        unsigned lo = 0, hi = c.last;
        while (lo < hi) {
            const unsigned mid = lo + (hi - lo) / 2;
            if (delayHundredths(mid, context.delayMaster) < target) lo = mid + 1;
            else hi = mid;
        }
        return delayHundredths(lo, context.delayMaster) == target ? lo : invalid;
    }
    for (unsigned w = 0; w <= c.last; ++w) {
        std::string_view candidate(label(id, w, context, buffer));
        if (sameLabel(text, candidate)) return w;
        if (id == rtMid
#ifdef LEX480_EXTENDED_REVERBS
            || id == randomRtID || id == ambienceRtID
#endif
        ) {
            candidate.remove_prefix(candidate.find(' ') + 1);
            if (sameLabel(text, candidate) || sameLabel(text, candidate.substr(0, candidate.find(' ')))) return w;
        }
    }
    if (c.factoryOnlyLabel && sameLabel(text, c.factoryOnlyLabel)) return c.factoryOnlyWord;
    return invalid;
}

} // namespace larc
