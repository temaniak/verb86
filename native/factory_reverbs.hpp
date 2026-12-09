#pragma once

#include "factory_availability.hpp"

#include "controller_api.hpp"
#include "larc_parameters.hpp"
#ifdef LEX480_EXTERNAL_ROM
#include "rom_v410.hpp"
#endif
#include <AudioToolbox/AudioToolbox.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace factory {

struct Preset {
    AUPreset au;
    unsigned board;
    unsigned family;
    unsigned faders;
    std::array<unsigned, 25> words;
};
// Generated from the local 4.10 factory records. The first two entries are
// the original Hall and Delay defaults, with their original AU program IDs.
#include "factory-reverbs.inc"

inline bool available(const Preset& preset) noexcept {
    return publishedFactoryNumber(preset.au.presetNumber);
}
static_assert(presets.size() <= 256);

inline const Preset* find(SInt32 number) {
    if (!publishedFactoryNumber(number)) return nullptr;
    const auto it = std::find_if(presets.begin(), presets.end(),
        [=](const Preset& preset) { return preset.au.presetNumber == number; });
    return it != presets.end() ? &*it : nullptr;
}

// Factory property calls run on the control side. Notify outside the lock
// so hosts can re-read the parameter list or remove their listener.
class Observers {
    struct Entry {
        AudioUnitPropertyID property;
        AudioUnitPropertyListenerProc proc;
        void* context;
    };
    std::mutex guard;
    std::shared_ptr<const std::vector<Entry>> list;
public:
    static bool dependsOnPreset(AudioUnitPropertyID p) {
        return p == kAudioUnitProperty_PresentPreset || p == kAudioUnitProperty_ParameterList ||
               p == kAudioUnitProperty_ParameterClumpName || p == kAudioUnitProperty_ParameterValueStrings ||
               p == kAudioUnitProperty_ParameterInfo || p == kAudioUnitProperty_TailTime ||
               p == kAudioUnitProperty_Latency;
    }
    OSStatus add(AudioUnitPropertyID p, AudioUnitPropertyListenerProc proc, void* context) {
        if (!proc) return kAudioUnitErr_InvalidPropertyValue;
        std::lock_guard lock(guard);
        try {
            auto next = list ? std::make_shared<std::vector<Entry>>(*list) : std::make_shared<std::vector<Entry>>();
            next->push_back({p, proc, context});
            list = std::move(next);
        }
        catch (const std::bad_alloc&) { return kAudio_MemFullError; }
        return noErr;
    }
    OSStatus remove(AudioUnitPropertyID p, AudioUnitPropertyListenerProc proc, void* context, bool matchContext) {
        std::lock_guard lock(guard);
        if (!list) return noErr;
        try {
            auto next = std::make_shared<std::vector<Entry>>(*list);
            std::erase_if(*next, [&](const Entry& e) {
                return e.property == p && e.proc == proc && (!matchContext || e.context == context);
            });
            list = std::move(next);
        } catch (const std::bad_alloc&) { return kAudio_MemFullError; }
        return noErr;
    }
    void changed(AudioUnit unit, std::optional<AudioUnitPropertyID> property = std::nullopt,
                 AudioUnitScope scope = kAudioUnitScope_Global) {
        std::shared_ptr<const std::vector<Entry>> listeners;
        {
            std::lock_guard lock(guard);
            listeners = list;
        }
        if (!listeners) return;
        for (const auto& e : *listeners) {
            if (property ? e.property != *property : !dependsOnPreset(e.property)) continue;
            e.proc(e.context, unit, e.property, scope,
                   e.property == kAudioUnitProperty_ParameterValueStrings ? larc::program : 0);
        }
    }
};

} // namespace factory

#include "factory_bank.hpp"
