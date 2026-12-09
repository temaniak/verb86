// Both firmware programs are prepared in Initialize. Render advances only
// the selected board. A program change discards the outgoing audio history.
#include "controller_api.hpp"
#include "au_host_sample_rate.hpp"
#include "factory_playback.hpp"
#ifdef LEX480_FACTORY_REVERBS
#include "factory_session.hpp"
#endif
#include "larc_parameters.hpp"
#ifdef LEX480_FACTORY_REVERBS
#include "factory_reverbs.hpp"
#include "preset_browser.hpp"
#include "au_view_identity.hpp"
#include <pthread.h>
#include <mach/mach.h>
#include <mach/thread_policy.h>
#endif

#include <AudioToolbox/AudioToolbox.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <new>

namespace {

using namespace lex480::playback;
#ifdef LEX480_FACTORY_REVERBS
struct RenderScope {
    std::atomic<pthread_t>& current;
    bool entered;
    explicit RenderScope(std::atomic<pthread_t>& thread) : current(thread) {
        pthread_t empty = nullptr;
        entered = thread.compare_exchange_strong(empty, pthread_self(), std::memory_order_acq_rel);
    }
    ~RenderScope() { if (entered) current.store(nullptr, std::memory_order_release); }
};
bool controlScheduler(const std::atomic<pthread_t>& rendering) noexcept {
    if (rendering.load(std::memory_order_acquire) == pthread_self()) return false;
    thread_time_constraint_policy_data_t policy{};
    mach_msg_type_number_t count = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
    boolean_t usesDefault = FALSE;
    return thread_policy_get(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                             reinterpret_cast<thread_policy_t>(&policy), &count, &usesDefault) == KERN_SUCCESS &&
           usesDefault;
}
#endif
constexpr Float64 sampleRate = lex480::au_rate::engineRate;
constexpr unsigned maxHostFrames = 16384;

struct AudioBuffers {
    UInt32 count;
    AudioBuffer buffers[2];
    AudioBufferList* list() { return reinterpret_cast<AudioBufferList*>(this); }
};
static_assert(offsetof(AudioBuffers, buffers) == offsetof(AudioBufferList, mBuffers));
static_assert(std::atomic<unsigned>::is_always_lock_free);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<AURenderCallbackStruct>::is_always_lock_free);
static_assert(std::atomic<AudioUnitConnection>::is_always_lock_free);

AudioStreamBasicDescription format(bool planar = true, double rate = sampleRate) {
    const UInt32 flags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked |
        (planar ? kAudioFormatFlagIsNonInterleaved : 0u);
    const UInt32 stride = planar ? sizeof(float) : 2 * sizeof(float);
    return {rate, kAudioFormatLinearPCM, flags, stride, 1, stride, 2, 32, 0};
}

bool validFormat(AudioStreamBasicDescription proposed) {
    const auto expected = format((proposed.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0);
    return lex480::au_rate::HostSampleRate::supports(proposed.mSampleRate) && proposed.mFormatID == expected.mFormatID &&
           proposed.mFormatFlags == expected.mFormatFlags && proposed.mBytesPerPacket == expected.mBytesPerPacket &&
           proposed.mFramesPerPacket == expected.mFramesPerPacket && proposed.mBytesPerFrame == expected.mBytesPerFrame &&
           proposed.mChannelsPerFrame == expected.mChannelsPerFrame && proposed.mBitsPerChannel == expected.mBitsPerChannel;
}

#ifdef LEX480_FACTORY_REVERBS
class UserPreset {
    mutable std::mutex guard;
    AUPreset preset{};
    std::array<std::uint64_t, 2> selections{};

    static std::array<std::uint64_t, 2> selectedPrograms(const factory::Bank& bank) {
        return {bank.desired(0), bank.desired(1)};
    }

public:
    ~UserPreset() { if (preset.presetName) CFRelease(preset.presetName); }

    void set(AUPreset next, const factory::Bank& bank) {
        if (next.presetName) CFRetain(next.presetName);
        const std::lock_guard lock(guard);
        if (preset.presetName) CFRelease(preset.presetName);
        preset = next;
        selections = selectedPrograms(bank);
    }

    AUPreset copy(const factory::Bank& bank) const {
        const std::lock_guard lock(guard);
        if (!preset.presetName || selections != selectedPrograms(bank)) return {};
        CFRetain(preset.presetName);
        return preset;
    }
};
#endif

class RenderNotifications {
    std::array<std::atomic<AURenderCallbackStruct>, 16> listeners{};
    std::atomic<unsigned> count{0};

public:
    OSStatus add(AURenderCallback proc, void* context) noexcept {
        if (!proc) return kAudioUnitErr_InvalidPropertyValue;
        for (const auto& entry : listeners) {
            const auto listener = entry.load(std::memory_order_acquire);
            if (listener.inputProc == proc && listener.inputProcRefCon == context) return noErr;
        }
        for (auto& entry : listeners) {
            AURenderCallbackStruct empty{};
            if (entry.compare_exchange_strong(empty, {proc, context})) {
                count.fetch_add(1, std::memory_order_release);
                return noErr;
            }
        }
        return kAudio_MemFullError;
    }

    void remove(AURenderCallback proc, void* context) noexcept {
        for (auto& entry : listeners) {
            auto listener = entry.load(std::memory_order_acquire);
            if (listener.inputProc == proc && listener.inputProcRefCon == context && listener.inputProc &&
                entry.compare_exchange_strong(listener, {}))
                count.fetch_sub(1, std::memory_order_release);
        }
    }

    void call(AudioUnitRenderActionFlags flags, const AudioTimeStamp* timestamp,
              UInt32 bus, UInt32 frames, AudioBufferList* buffers) const noexcept {
        if (!count.load(std::memory_order_acquire)) return;
        for (const auto& entry : listeners) {
            const auto listener = entry.load(std::memory_order_acquire);
            if (listener.inputProc) listener.inputProc(listener.inputProcRefCon, &flags, timestamp, bus, frames, buffers);
        }
    }
};

struct AUHost {
    AudioComponentPlugInInterface interface;
    std::atomic<AURenderCallbackStruct> pull{AURenderCallbackStruct{}};
    std::atomic<AudioUnitConnection> connection{AudioUnitConnection{}};
    RenderNotifications renderNotifications;
    AudioStreamBasicDescription input = format();
    std::array<AudioStreamBasicDescription, 2> output{format(), format()};
    UInt32 limit = maxFrames;
    UInt32 outputCount = 1;
    AudioComponentDescription description{};
    AudioTimeStamp cachedTime{};
    UInt32 cachedFrames = 0;
    std::array<float, 2 * maxHostFrames> inputSamples;
    std::array<std::array<float, 2 * maxHostFrames>, 2> outputSamples, renderCache;
    std::array<std::array<float, 2 * maxFrames>, 3> bridge;
    std::array<float, maxFrames> engineGain, hostGain;
    lex480::au_rate::HostSampleRate mainRate, auxRate;
    lex480::au_rate::GainSampleRate gainRate;
#ifdef LEX480_FACTORY_REVERBS
    factory::Observers observers;
    UserPreset userPreset;
    std::atomic<bool> bypassed{false};
    AudioUnit owner = nullptr;
    std::atomic<pthread_t> rendering{nullptr};
    void notify() { observers.changed(owner); }
#endif
};
using Unit = lex480::playback::Playback<AUHost>;
static_assert(offsetof(Unit, host) == 0 && offsetof(AUHost, interface) == 0);

OSStatus pullConnectedUnit(void* ref, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* timestamp,
                           UInt32, UInt32 frames, AudioBufferList* input) {
    const auto connection = static_cast<AUHost*>(ref)->connection.load(std::memory_order_acquire);
    return AudioUnitRender(connection.sourceAudioUnit, flags, timestamp, connection.sourceOutputNumber, frames, input);
}

OSStatus addRenderNotify(void* instance, AURenderCallback proc, void* context) {
    return static_cast<Unit*>(instance)->host.renderNotifications.add(proc, context);
}

OSStatus removeRenderNotify(void* instance, AURenderCallback proc, void* context) {
    static_cast<Unit*>(instance)->host.renderNotifications.remove(proc, context);
    return noErr;
}

OSStatus open(void* instance, AudioComponentInstance owner) {
#ifdef LEX480_FACTORY_REVERBS
    static_cast<Unit*>(instance)->host.owner = owner;
#else
    (void)instance;
    (void)owner;
#endif
    return noErr;
}

#ifdef LEX480_FACTORY_REVERBS
OSStatus addListener(void* instance, AudioUnitPropertyID property, AudioUnitPropertyListenerProc proc, void* context) {
    return static_cast<Unit*>(instance)->host.observers.add(property, proc, context);
}
OSStatus removeListener(void* instance, AudioUnitPropertyID property, AudioUnitPropertyListenerProc proc) {
    return static_cast<Unit*>(instance)->host.observers.remove(property, proc, nullptr, false);
}
OSStatus removeListenerData(void* instance, AudioUnitPropertyID property, AudioUnitPropertyListenerProc proc, void* ctx) {
    return static_cast<Unit*>(instance)->host.observers.remove(property, proc, ctx, true);
}
#endif

OSStatus uninitialize(void* instance) {
    auto& unit = *static_cast<Unit*>(instance);
#ifdef LEX480_FACTORY_REVERBS
    unit.bank.stop();
#endif
    for (auto& board : unit.boards) {
        lex480_controller_destroy(board.engine);
        board = {};
    }
    unit.clearAudio();
    unit.host.cachedFrames = 0;
    unit.host.mainRate.reset();
    unit.host.auxRate.reset();
    unit.host.gainRate.reset();
#ifdef LEX480_PITCH_FADERS
    for (auto& display : unit.pitchDisplay) display.store(0, std::memory_order_relaxed);
#endif
#if defined(LEX480_PITCH_FADERS) || defined(LEX480_DOPPLER_FADERS)
    for (auto& request : unit.larcActionRequest) request.store(0, std::memory_order_relaxed);
#endif
    return noErr;
}

OSStatus close(void* instance) {
    uninitialize(instance);
    delete static_cast<Unit*>(instance);
    return noErr;
}

OSStatus initialize(void* instance) {
    auto& unit = *static_cast<Unit*>(instance);
#ifdef LEX480_EXTERNAL_ROM
    if (unit.bank.started()) return noErr;
#else
    if (unit.boards[0].engine) return noErr;
#endif
    const auto hostRate = unit.host.output[0].mSampleRate;
    if (unit.host.input.mSampleRate != hostRate ||
        (unit.host.outputCount == 2 && unit.host.output[1].mSampleRate != hostRate))
        return kAudioUnitErr_FormatNotSupported;
    try {
        unit.host.mainRate.prepare(hostRate);
        unit.host.auxRate.prepare(hostRate);
        unit.host.gainRate.prepare(hostRate);
#ifdef LEX480_FACTORY_REVERBS
        const float initialDry = 1.0f - static_cast<float>(unit.wetMix.load(std::memory_order_relaxed)) / larc::fullWet;
        unit.host.gainRate.primeOutput({initialDry});
#endif
        Dl_info image{};
        if (!dladdr(reinterpret_cast<const void*>(&initialize), &image) || !image.dli_fname)
            return kAudioUnitErr_FailedInitialization;
        const auto resources = std::filesystem::path(image.dli_fname).parent_path().parent_path() / "Resources";
#ifdef LEX480_FACTORY_REVERBS
        if (!unit.bank.initialize(resources, unit.boards, [&unit] { unit.host.notify(); })) {
            uninitialize(instance);
            return kAudioUnitErr_FailedInitialization;
        }
#else
        std::ifstream configuration(resources / "prepared-paths.txt");
        std::ifstream promFile(resources / "experimental-proms.bin", std::ios::binary);
        std::array<std::uint16_t, 1024> rows{}, candidates{};
        if (!promFile.read(reinterpret_cast<char*>(rows.data()), sizeof(rows)) ||
            !promFile.read(reinterpret_cast<char*>(candidates.data()), sizeof(candidates)))
            return kAudioUnitErr_FailedInitialization;
        std::array<char, 256> error{};
        std::string prepared;
        for (unsigned index = 0; index < unit.boards.size(); ++index) {
            auto& board = unit.boards[index];
            if (std::getline(configuration, prepared) && !prepared.empty())
                board.engine = lex480_controller_create(prepared.c_str(), rows.data(), candidates.data(),
                                                        error.data(), error.size());
            if (!board.engine || !lex480_controller_prepare_audio(board.engine)) {
                uninitialize(instance);
                return kAudioUnitErr_FailedInitialization;
            }
        }
#endif
        for (unsigned m = 0; m < unit.boards.size(); ++m) unit.resetApplied(m);
        unit.active = unit.routing.load().mode == lex480::Configuration::Legacy
                    ? static_cast<unsigned>(unit.legacySelection.load()) : 0;
    } catch (...) {
        uninitialize(instance);
        return kAudioUnitErr_FailedInitialization;
    }
    return noErr;
}

bool global(AudioUnitScope scope) { return scope == kAudioUnitScope_Global; }
bool bus(AudioUnitScope scope) { return scope == kAudioUnitScope_Input || scope == kAudioUnitScope_Output; }

unsigned auParameterWord(const Unit& unit, unsigned machine, unsigned id, float value) noexcept {
#ifdef LEX480_FACTORY_REVERBS
    if (id == program && value >= 0.0f && value <= static_cast<float>(factory::presets.size() - 1))
        value = std::round(value);
#endif
    return parameterWord(unit, machine, id, value);
}

constexpr std::array<AUDependentParameter, 2> hallDependents{{
    {kAudioUnitScope_Global, larc::rtMid}, {kAudioUnitScope_Global, larc::spread}}};
constexpr std::array<AUDependentParameter, 4> delayDependents{{
    {kAudioUnitScope_Global, 2}, {kAudioUnitScope_Global, 6}, {kAudioUnitScope_Global, 9}, {kAudioUnitScope_Global, 10}}};
#ifdef LEX480_EXTENDED_REVERBS
constexpr std::array<AUDependentParameter, 2> randomDependents{{
    {kAudioUnitScope_Global, larc::randomRtID}, {kAudioUnitScope_Global, larc::randomSpreadID}}};
constexpr std::array<AUDependentParameter, 1> ambienceDependents{{{kAudioUnitScope_Global, larc::ambienceRtID}}};
#endif
#ifdef LEX480_DOPPLER_FADERS
constexpr std::array<AUDependentParameter, 2> dopplerSpeedDependents{{
    {kAudioUnitScope_Global, larc::dopplerTimeID}, {kAudioUnitScope_Global, larc::dopplerDistanceID}}};
constexpr std::array<AUDependentParameter, 1> dopplerTimeDependents{{{kAudioUnitScope_Global, larc::dopplerDistanceID}}};
#endif
#ifdef LEX480_FACTORY_REVERBS
constexpr auto programDependents = [] {
    std::array<AUDependentParameter, parameters.size()-1> list{};
    unsigned n = 0;
    for (auto id : parameters) if (id != program) list[n++] = {kAudioUnitScope_Global, id};
    return list;
}();
#endif

OSStatus propertyInfo(void* instance, AudioUnitPropertyID property, AudioUnitScope scope, AudioUnitElement element,
                      UInt32* size, Boolean* writable) {
    auto& unit = *static_cast<Unit*>(instance);
    const bool outputBusProperty = scope == kAudioUnitScope_Output && element < unit.host.outputCount
        && (property == kAudioUnitProperty_StreamFormat || property == kAudioUnitProperty_SampleRate ||
            property == kAudioUnitProperty_ElementName);
    if (element != 0 && !outputBusProperty && property != kAudioUnitProperty_ParameterInfo &&
        property != kAudioUnitProperty_ParameterValueStrings &&
        property != kAudioUnitProperty_DependentParameters) return kAudioUnitErr_InvalidElement;
    UInt32 bytes = 0;
    bool write = false;
    switch (property) {
#ifdef LEX480_FACTORY_REVERBS
    case kAudioUnitProperty_ClassInfo:
        if (global(scope)) { bytes = sizeof(CFDictionaryRef); write = true; }
        break;
    case lex480::routingProperty:
        if (global(scope)) { bytes = sizeof(lex480::Routing); write = true; }
        break;
    case kAudioUnitProperty_FactoryPresets:
        if (global(scope)) bytes = sizeof(CFArrayRef);
        break;
    case kAudioUnitProperty_PresentPreset:
        if (global(scope)) { bytes = sizeof(AUPreset); write = true; }
        break;
    case kAudioUnitProperty_BypassEffect:
        if (global(scope)) { bytes = sizeof(UInt32); write = true; }
        break;
    case kAudioUnitProperty_CocoaUI:
        if (global(scope)) bytes = sizeof(AudioUnitCocoaViewInfo);
        break;
    case lex480::killDryProperty:
        if (global(scope)) { bytes = sizeof(UInt32); write = true; }
        break;
#if defined(LEX480_PITCH_FADERS) || defined(LEX480_DOPPLER_FADERS)
    case lex480::larcActionProperty:
        if (global(scope)) { bytes = sizeof(UInt32); write = true; }
        break;
#endif
    case lex480::editorStateProperty:
        if (global(scope)) bytes = sizeof(lex480::EditorState);
        break;
#ifdef LEX480_EXTERNAL_ROM
    case lex480::romSourceProperty:
        if (global(scope)) { bytes = sizeof(CFStringRef); write = true; }
        break;
#endif
#endif
    case kAudioUnitProperty_StreamFormat:
        if (bus(scope)) {
            bytes = sizeof(AudioStreamBasicDescription);
            write = true;
        }
        break;
    case kAudioUnitProperty_MakeConnection:
        if (scope == kAudioUnitScope_Input || global(scope)) { bytes = sizeof(AudioUnitConnection); write = true; }
        break;
    case kAudioUnitProperty_SampleRate:
        if (bus(scope) || global(scope)) { bytes = sizeof(Float64); write = true; }
        break;
    case kAudioUnitProperty_ElementCount:
        if (bus(scope) || global(scope)) bytes = sizeof(UInt32);
        write = scope == kAudioUnitScope_Output;
        break;
    case kAudioUnitProperty_ElementName:
        if (scope == kAudioUnitScope_Output) bytes = sizeof(CFStringRef);
        break;
    case kAudioUnitProperty_MaximumFramesPerSlice:
        if (global(scope)) {
            bytes = sizeof(UInt32);
            write = true;
        }
        break;
    case kAudioUnitProperty_InPlaceProcessing:
        if (global(scope)) bytes = sizeof(UInt32);
        break;
    case kAudioUnitProperty_SupportedNumChannels:
        if (global(scope)) bytes = unit.host.outputCount * sizeof(AUChannelInfo);
        break;
    case kAudioUnitProperty_Latency:
    case kAudioUnitProperty_TailTime:
        if (global(scope)) bytes = sizeof(Float64);
        break;
    case kAudioUnitProperty_SetRenderCallback:
        if (scope == kAudioUnitScope_Input) {
            bytes = sizeof(AURenderCallbackStruct);
            write = true;
        }
        break;
    case kAudioUnitProperty_ParameterList: {
        std::array<AudioUnitParameterID, parameters.size() + 1> visible;
        if (global(scope)) bytes = unit.listParameters(visible);
        break;
    }
    case kAudioUnitProperty_ParameterInfo:
        if (global(scope) && (unit.hasFader(element)
#ifdef LEX480_FACTORY_REVERBS
                              || element == larc::globalMix
#endif
                              )) bytes = sizeof(AudioUnitParameterInfo);
        break;
    case kAudioUnitProperty_ParameterValueStrings:
        if (global(scope) && unit.hasFader(element) && larc::controls[element].unit == kAudioUnitParameterUnit_Indexed)
            bytes = sizeof(CFArrayRef);
        break;
    case kAudioUnitProperty_ParameterClumpName:
        if (global(scope)) bytes = sizeof(AudioUnitParameterNameInfo);
        break;
    case kAudioUnitProperty_DependentParameters:
#ifdef LEX480_FACTORY_REVERBS
        if (global(scope) && element == program) bytes = sizeof(programDependents);
#endif
        if (global(scope) && (element == larc::dco || larc::sizeControl(element))) bytes = sizeof(hallDependents);
        if (global(scope) && element == larc::master) bytes = sizeof(delayDependents);
#ifdef LEX480_EXTENDED_REVERBS
        if (global(scope) && unit.hasFader(element)) {
            if (element == larc::randomModeID || element == larc::randomSizeID) bytes = sizeof(randomDependents);
            if (element == larc::ambienceSizeID) bytes = sizeof(ambienceDependents);
        }
#endif
#ifdef LEX480_DOPPLER_FADERS
        if (global(scope) && unit.hasFader(element)) {
            if (element == larc::dopplerSpeedID) bytes = sizeof(dopplerSpeedDependents);
            if (element == larc::dopplerTimeID) bytes = sizeof(dopplerTimeDependents);
        }
#endif
#ifdef LEX480_MASTERING_LEVELS
        if (global(scope) && unit.hasFader(element) && larc::otherMasteringLevel(element) != larc::invalid)
            bytes = sizeof(AUDependentParameter);
#endif
        break;
    case kAudioUnitProperty_ParameterStringFromValue:
        if (global(scope)) bytes = sizeof(AudioUnitParameterStringFromValue);
        break;
    case kAudioUnitProperty_ParameterValueFromString:
        if (global(scope)) bytes = sizeof(AudioUnitParameterValueFromString);
        break;
    default:
        break;
    }
    if (!bytes) return kAudioUnitErr_InvalidProperty;
    if (size) *size = bytes;
    if (writable) *writable = write;
    return noErr;
}

template<typename T>
OSStatus copyProperty(void* data, UInt32* size, const T& value) {
    if (!data || !size || *size < sizeof(T)) return kAudioUnitErr_InvalidPropertyValue;
    std::memcpy(data, &value, sizeof(T));
    *size = sizeof(T);
    return noErr;
}

#ifdef LEX480_FACTORY_REVERBS
AUPreset copyPresentPreset(const Unit& unit) {
    const auto custom = unit.host.userPreset.copy(unit.bank);
    if (custom.presetName) return custom;
    const auto machine = unit.editorMachine();
    const auto preset = factory::presets[factory::Bank::index(machine, unit.bank.desired(machine))].au;
    CFRetain(preset.presetName);
    return preset;
}

CFDictionaryRef savedClassInfo(const Unit& unit) {
    const auto state = saveSession(unit);
    const auto dictionary = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                                       &kCFTypeDictionaryValueCallBacks);
    if (!dictionary) return nullptr;
    const auto data = CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(&state), sizeof(state));
    if (!data) { CFRelease(dictionary); return nullptr; }
    CFDictionarySetValue(dictionary, CFSTR(kAUPresetDataKey), data);
    CFRelease(data);
    const auto& d = unit.host.description;
    for (const auto& [key, value] : std::array<std::pair<CFStringRef, UInt32>, 4>{{
             {CFSTR(kAUPresetVersionKey), 0}, {CFSTR(kAUPresetTypeKey), d.componentType},
             {CFSTR(kAUPresetSubtypeKey), d.componentSubType}, {CFSTR(kAUPresetManufacturerKey), d.componentManufacturer}}}) {
        const auto number = CFNumberCreate(nullptr, kCFNumberSInt32Type, &value);
        if (!number) { CFRelease(dictionary); return nullptr; }
        CFDictionarySetValue(dictionary, key, number);
        CFRelease(number);
    }
    const auto preset = copyPresentPreset(unit);
    CFDictionarySetValue(dictionary, CFSTR(kAUPresetNameKey), preset.presetName);
    CFRelease(preset.presetName);
    if (preset.presetNumber < 0) {
        const auto number = CFNumberCreate(nullptr, kCFNumberSInt32Type, &preset.presetNumber);
        if (!number) { CFRelease(dictionary); return nullptr; }
        CFDictionarySetValue(dictionary, CFSTR(kAUPresetNumberKey), number);
        CFRelease(number);
    }
    return dictionary;
}

bool restoreClassInfo(Unit& unit, CFDictionaryRef dictionary) {
    if (!dictionary || CFGetTypeID(dictionary) != CFDictionaryGetTypeID()) return false;
    const auto blob = CFDictionaryGetValue(dictionary, CFSTR(kAUPresetDataKey));
    if (!blob || CFGetTypeID(blob) != CFDataGetTypeID()) return false;
    AUPreset preset{};
    if (const auto number = CFDictionaryGetValue(dictionary, CFSTR(kAUPresetNumberKey))) {
        if (CFGetTypeID(number) != CFNumberGetTypeID() ||
            !CFNumberGetValue(static_cast<CFNumberRef>(number), kCFNumberSInt32Type, &preset.presetNumber)) return false;
        if (preset.presetNumber < 0) {
            const auto name = CFDictionaryGetValue(dictionary, CFSTR(kAUPresetNameKey));
            if (!name || CFGetTypeID(name) != CFStringGetTypeID()) return false;
            preset.presetName = static_cast<CFStringRef>(name);
        }
    }
    const auto data = static_cast<CFDataRef>(blob);
    Session state;
    if (!decodeSession(state, CFDataGetBytePtr(data), static_cast<std::size_t>(CFDataGetLength(data))) ||
        !restoreSession(unit, state)) return false;
    unit.host.userPreset.set(preset, unit.bank);
    return true;
}
#endif

OSStatus getProperty(void* instance, AudioUnitPropertyID property, AudioUnitScope scope, AudioUnitElement element,
                     void* data, UInt32* size) {
    if (const auto status = propertyInfo(instance, property, scope, element, nullptr, nullptr)) return status;
    auto& unit = *static_cast<Unit*>(instance);
    switch (property) {
#ifdef LEX480_FACTORY_REVERBS
    case kAudioUnitProperty_ClassInfo: {
        if (!data || !size || *size < sizeof(CFDictionaryRef)) return kAudioUnitErr_InvalidPropertyValue;
        const auto info = savedClassInfo(unit);
        return info ? copyProperty(data, size, info) : OSStatus{kAudio_MemFullError};
    }
    case lex480::routingProperty:
        return copyProperty(data, size, unit.routing.load());
    case lex480::killDryProperty:
        return copyProperty(data, size, UInt32{unit.dryKilled()});
#ifdef LEX480_EXTERNAL_ROM
    case lex480::romSourceProperty: {
        if (!data || !size || *size < sizeof(CFStringRef)) return kAudioUnitErr_InvalidPropertyValue;
        try {
            const auto path = lex480::rom::selectedPath();
            const auto text = CFStringCreateWithCString(nullptr, path.c_str(), kCFStringEncodingUTF8);
            return text ? copyProperty(data, size, text) : OSStatus{kAudio_MemFullError};
        } catch (const std::exception&) {
            return kAudio_MemFullError;
        }
    }
#endif
    case lex480::editorStateProperty: {
        lex480::EditorState state{};
        static_assert(larc::controls.size() <= state.words.size());
        state.route = unit.routing.load();
        state.separateAux = unit.host.outputCount == 2;
        const auto board = unit.editorMachine(state.route);
        state.machine = static_cast<std::uint8_t>(board);
        state.token = unit.bank.desired(board);
        state.preset = factory::presets[factory::Bank::index(board, state.token)].au.presetNumber;
        state.killDry = unit.dryKilled();
        state.wetMix = static_cast<std::uint8_t>(unit.wetMix.load());
#ifdef LEX480_PITCH_FADERS
        if (Unit::isPitch(board, state.token)) state.pitchSteps = unit.pitchSteps(board, state.token);
#endif
#ifdef LEX480_EXTERNAL_ROM
        state.romStatus = static_cast<UInt32>(unit.bank.romStatus());
        state.romReady = unit.bank.romReady();
#endif
        for (auto id : parameters) {
            const auto& c = larc::controls[id];
            if (factory::Bank::hasFader(c, board, state.token))
                state.words[id] = static_cast<UInt16>(unit.word(board, id, state.token));
        }
        return copyProperty(data, size, state);
    }
    case kAudioUnitProperty_CocoaUI: {
        if (!data || !size || *size < sizeof(AudioUnitCocoaViewInfo)) return kAudioUnitErr_InvalidPropertyValue;
        Dl_info image{};
        if (!dladdr(reinterpret_cast<const void*>(&getProperty), &image) || !image.dli_fname)
            return kAudioUnitErr_InvalidPropertyValue;
        const auto bundle = std::filesystem::path(image.dli_fname).parent_path().parent_path().parent_path();
        const auto& path = bundle.native();
        const auto url = CFURLCreateFromFileSystemRepresentation(nullptr,
            reinterpret_cast<const UInt8*>(path.data()), path.size(), true);
        if (!url) return kAudio_MemFullError;
        const auto viewClass = static_cast<CFStringRef>(CFRetain(CFSTR(LEX480_STRINGIFY(LEX480_VIEW_FACTORY))));
        return copyProperty(data, size, AudioUnitCocoaViewInfo{url, {viewClass}});
    }
    case kAudioUnitProperty_FactoryPresets: {
        if (!data || !size || *size < sizeof(CFArrayRef)) return kAudioUnitErr_InvalidPropertyValue;
        std::array<const void*, factory::presets.size()> entries;
        CFIndex count = 0;
        for (const auto& preset : factory::presets)
            if (factory::available(preset)) entries[count++] = &preset.au;
        const auto list = CFArrayCreate(nullptr, entries.data(), count, nullptr);
        return list ? copyProperty(data, size, list) : OSStatus{kAudio_MemFullError};
    }
    case kAudioUnitProperty_PresentPreset: {
        if (!data || !size || *size < sizeof(AUPreset)) return kAudioUnitErr_InvalidPropertyValue;
        return copyProperty(data, size, copyPresentPreset(unit));
    }
    case kAudioUnitProperty_BypassEffect:
        return copyProperty(data, size, UInt32{unit.host.bypassed.load(std::memory_order_relaxed)});
#endif
    case kAudioUnitProperty_StreamFormat:
        return copyProperty(data, size, scope == kAudioUnitScope_Input ? unit.host.input : unit.host.output[element]);
    case kAudioUnitProperty_SampleRate:
        return copyProperty(data, size, scope == kAudioUnitScope_Input ? unit.host.input.mSampleRate
                                                                       : unit.host.output[element].mSampleRate);
    case kAudioUnitProperty_ElementCount:
        return copyProperty(data, size, scope == kAudioUnitScope_Output ? unit.host.outputCount : UInt32{1});
    case kAudioUnitProperty_ElementName:
        return copyProperty(data, size, static_cast<CFStringRef>(CFRetain(element == 0 ? CFSTR("Main") : CFSTR("Aux"))));
    case kAudioUnitProperty_MaximumFramesPerSlice: return copyProperty(data, size, unit.host.limit);
    case kAudioUnitProperty_SetRenderCallback: {
        const auto pull = unit.host.pull.load(std::memory_order_acquire);
        const AURenderCallback connection = pullConnectedUnit;
        return copyProperty(data, size, pull.inputProc == connection ? AURenderCallbackStruct{} : pull);
    }
    case kAudioUnitProperty_InPlaceProcessing: return copyProperty(data, size, UInt32{0});
    case kAudioUnitProperty_SupportedNumChannels:
        // The extra pair is available after the host enables the stereo Aux bus.
        if (unit.host.outputCount == 2) return copyProperty(data, size, std::array<AUChannelInfo, 2>{{{2, 2}, {2, -4}}});
        return copyProperty(data, size, AUChannelInfo{2, 2});
    case kAudioUnitProperty_Latency: {
        const auto rate = unit.host.output[0].mSampleRate;
        const auto samples = lex480::au_rate::HostSampleRate::latencyAt(rate, lex480::latency(unit.routing.load().mode));
        return copyProperty(data, size, samples / rate);
    }
    case kAudioUnitProperty_TailTime: return copyProperty(data, size, tailSeconds(unit));
    case kAudioUnitProperty_ParameterList: {
        std::array<AudioUnitParameterID, parameters.size() + 1> visible;
        const auto bytes = unit.listParameters(visible);
        if (!data || !size || *size < bytes) return kAudioUnitErr_InvalidPropertyValue;
        std::memcpy(data, visible.data(), bytes);
        *size = bytes;
        return noErr;
    }
    case kAudioUnitProperty_ParameterInfo: {
        AudioUnitParameterInfo info{};
#ifdef LEX480_FACTORY_REVERBS
        if (element == larc::globalMix) {
            std::strcpy(info.name, larc::globalMixName);
            info.unit = kAudioUnitParameterUnit_Percent;
            info.maxValue = info.defaultValue = larc::fullWet;
            info.flags = kAudioUnitParameterFlag_IsReadable | kAudioUnitParameterFlag_IsWritable |
                         kAudioUnitParameterFlag_ValuesHaveStrings;
            return copyProperty(data, size, info);
        }
#endif
        const auto& c = larc::controls[element];
        std::strcpy(info.name, c.name);
        info.unit = c.unit;
        info.minValue = larc::auValue(element, 0);
        const auto factoryWord = unit.factoryWord(element, unit.tokenFor(element));
        info.defaultValue = larc::auValue(element, factoryWord);
        info.maxValue = larc::auValue(element, std::max(c.last, factoryWord));
        info.flags = kAudioUnitParameterFlag_IsReadable | kAudioUnitParameterFlag_IsWritable |
                     kAudioUnitParameterFlag_ValuesHaveStrings;
#ifdef LEX480_FACTORY_REVERBS
        if (element == program) {
            info.maxValue = factory::presets.size() - 1;
            info.flags |= kAudioUnitParameterFlag_IsGlobalMeta | kAudioUnitParameterFlag_ExpertMode;
        }
#endif
        if (element != program) {
            info.clumpID = c.board + 1;
            info.flags |= kAudioUnitParameterFlag_HasClump;
        }
        if (element == larc::dco || element == larc::master || larc::sizeControl(element)) info.flags |= kAudioUnitParameterFlag_IsGlobalMeta;
#ifdef LEX480_EXTENDED_REVERBS
        if (element == larc::randomModeID || element == larc::randomSizeID || element == larc::ambienceSizeID)
            info.flags |= kAudioUnitParameterFlag_IsGlobalMeta;
#endif
        if (c.last > 127) info.flags |= kAudioUnitParameterFlag_IsHighResolution;
        return copyProperty(data, size, info);
    }
    case kAudioUnitProperty_ParameterValueStrings: {
        if (!data || !size || *size < sizeof(CFArrayRef)) return kAudioUnitErr_InvalidPropertyValue;
        const auto array = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
        if (!array) return kAudio_MemFullError;
#ifdef LEX480_FACTORY_REVERBS
        if (element == program) {
            for (const auto& preset : factory::presets)
                CFArrayAppendValue(array, factory::available(preset) ? preset.au.presetName : CFSTR("Unavailable"));
            return copyProperty(data, size, array);
        }
#endif
        for (const char* label : larc::controls[element].labels) {
            auto string = CFStringCreateWithCString(nullptr, label, kCFStringEncodingASCII);
            if (!string) { CFRelease(array); return kAudio_MemFullError; }
            CFArrayAppendValue(array, string);
            CFRelease(string);
        }
        return copyProperty(data, size, array);
    }
    case kAudioUnitProperty_ParameterClumpName: {
        if (!data || !size || *size < sizeof(AudioUnitParameterNameInfo)) return kAudioUnitErr_InvalidPropertyValue;
        auto& request = *static_cast<AudioUnitParameterNameInfo*>(data);
        if (request.inID != 1 && request.inID != 2) return kAudioUnitErr_InvalidParameter;
        auto name = request.inID == 1 ? CFSTR("Large Hall 1.1") : CFSTR("Double Delay 6.2");
#ifdef LEX480_FACTORY_REVERBS
        if (unit.routing.load().mode != lex480::Configuration::Legacy) {
            name = factory::presets[unit.publicWord(program)].au.presetName;
        } else if (request.inID == 1) {
            const auto index = factory::Bank::index(0, unit.bank.desired(0));
            name = index == 0 ? CFSTR("Large Hall 1.1") : factory::presets[index].au.presetName;
        }
#endif
        CFIndex length = CFStringGetLength(name);
        if (request.inDesiredLength > 0) length = std::min<CFIndex>(length, request.inDesiredLength);
        request.outName = CFStringCreateWithSubstring(nullptr, name, CFRangeMake(0, length));
        *size = sizeof(request);
        return request.outName ? OSStatus{noErr} : OSStatus{kAudio_MemFullError};
    }
    case kAudioUnitProperty_DependentParameters:
#ifdef LEX480_FACTORY_REVERBS
        if (element == program) return copyProperty(data, size, programDependents);
#endif
#ifdef LEX480_EXTENDED_REVERBS
        if (element == larc::randomModeID || element == larc::randomSizeID) return copyProperty(data, size, randomDependents);
        if (element == larc::ambienceSizeID) return copyProperty(data, size, ambienceDependents);
#endif
#ifdef LEX480_DOPPLER_FADERS
        if (element == larc::dopplerSpeedID) return copyProperty(data, size, dopplerSpeedDependents);
        if (element == larc::dopplerTimeID) return copyProperty(data, size, dopplerTimeDependents);
#endif
#ifdef LEX480_MASTERING_LEVELS
        if (const auto other = larc::otherMasteringLevel(element); other != larc::invalid)
            return copyProperty(data, size, AUDependentParameter{kAudioUnitScope_Global, other});
#endif
        return element == larc::master ? copyProperty(data, size, delayDependents) : copyProperty(data, size, hallDependents);
    case kAudioUnitProperty_ParameterStringFromValue: {
        if (!data || !size || *size < sizeof(AudioUnitParameterStringFromValue)) return kAudioUnitErr_InvalidPropertyValue;
        auto& text = *static_cast<AudioUnitParameterStringFromValue*>(data);
        const auto id = text.inParamID;
#ifdef LEX480_FACTORY_REVERBS
        if (id == larc::globalMix) {
            const auto percent = text.inValue ? larc::wetMixWord(*text.inValue) : unit.wetMix.load();
            if (percent == larc::invalid) return kAudioUnitErr_InvalidParameterValue;
            text.outString = CFStringCreateWithFormat(nullptr, nullptr, CFSTR("%u %%"), percent);
            *size = sizeof(text);
            return text.outString ? OSStatus{noErr} : OSStatus{kAudio_MemFullError};
        }
#endif
        if (!unit.hasFader(id)) return kAudioUnitErr_InvalidParameter;
        const auto word = text.inValue ? auParameterWord(unit, unit.machineFor(id), id, *text.inValue)
                                       : unit.publicWord(id);
        if (word == larc::invalid) return kAudioUnitErr_InvalidParameterValue;
#ifdef LEX480_FACTORY_REVERBS
        if (id == program) {
            text.outString = static_cast<CFStringRef>(CFRetain(factory::presets[word].au.presetName));
            *size = sizeof(text);
            return noErr;
        }
#endif
        char buffer[32];
        text.outString = CFStringCreateWithCString(nullptr, larc::label(id, word, displayContext(unit), buffer),
                                                   kCFStringEncodingASCII);
        *size = sizeof(text);
        return text.outString ? OSStatus{noErr} : OSStatus{kAudio_MemFullError};
    }
    case kAudioUnitProperty_ParameterValueFromString: {
        if (!data || !size || *size < sizeof(AudioUnitParameterValueFromString)) return kAudioUnitErr_InvalidPropertyValue;
        auto& request = *static_cast<AudioUnitParameterValueFromString*>(data);
        const auto id = request.inParamID;
#ifdef LEX480_FACTORY_REVERBS
        if (id != larc::globalMix && !unit.hasFader(id)) return kAudioUnitErr_InvalidParameter;
#else
        if (!unit.hasFader(id)) return kAudioUnitErr_InvalidParameter;
#endif
        char text[64];
        if (!request.inString || !CFStringGetCString(request.inString, text, sizeof(text), kCFStringEncodingASCII))
            return kAudioUnitErr_InvalidParameterValue;
#ifdef LEX480_FACTORY_REVERBS
        if (id == larc::globalMix) {
            const auto percent = larc::wetMixFromText(text);
            if (percent == larc::invalid) return kAudioUnitErr_InvalidParameterValue;
            request.outValue = static_cast<float>(percent);
            *size = sizeof(request);
            return noErr;
        }
        if (id == program) {
            for (unsigned i = 0; i < factory::presets.size(); ++i) {
                if (factory::available(factory::presets[i]) &&
                    CFStringCompare(request.inString, factory::presets[i].au.presetName, kCFCompareCaseInsensitive) == kCFCompareEqualTo) {
                    request.outValue = i;
                    *size = sizeof(request);
                    return noErr;
                }
            }
            // Older sessions can still supply the two original mode names.
        }
#endif
        const auto current = unit.word(id);
        const auto word = larc::wordFromLabel(id, text, current, displayContext(unit));
        if (word == larc::invalid) return kAudioUnitErr_InvalidParameterValue;
        request.outValue = larc::auValue(id, word);
        if (word == larc::controls[id].factoryOnlyWord && parameterWord(unit, id, request.outValue) != word)
            return kAudioUnitErr_InvalidParameterValue;
        *size = sizeof(request);
        return noErr;
    }
    default: return kAudioUnitErr_InvalidProperty;
    }
}

OSStatus setProperty(void* instance, AudioUnitPropertyID property, AudioUnitScope scope, AudioUnitElement element,
                     const void* data, UInt32 size) {
    UInt32 expected = 0;
    Boolean writable = false;
    const auto status = propertyInfo(instance, property, scope, element, &expected, &writable);
    if (status) return status;
    if (!writable) return kAudioUnitErr_PropertyNotWritable;
    if (!data || expected != size) return kAudioUnitErr_InvalidPropertyValue;
    auto& unit = *static_cast<Unit*>(instance);
#ifdef LEX480_FACTORY_REVERBS
    if (property == kAudioUnitProperty_ClassInfo) {
        if (!restoreClassInfo(unit, *static_cast<const CFDictionaryRef*>(data))) return kAudioUnitErr_InvalidPropertyValue;
        unit.host.notify();
        return noErr;
    }
    if (property == kAudioUnitProperty_BypassEffect) {
        const bool bypass = *static_cast<const UInt32*>(data) != 0;
        if (unit.host.bypassed.exchange(bypass, std::memory_order_relaxed) != bypass &&
            controlScheduler(unit.host.rendering))
            unit.host.observers.changed(unit.host.owner, kAudioUnitProperty_BypassEffect);
        return noErr;
    }
    if (property == lex480::routingProperty) {
        const auto route = *static_cast<const lex480::Routing*>(data);
        if (!route.valid()) return kAudioUnitErr_InvalidPropertyValue;
        // The compatibility mode is restored only with its matching program layout.
        if (route.mode == lex480::Configuration::Legacy && unit.routing.load().mode != route.mode)
            return kAudioUnitErr_InvalidPropertyValue;
        unit.routing.store(route);
        unit.host.notify();
        return noErr;
    }
    if (property == lex480::killDryProperty) {
        UInt32 kill;
        std::memcpy(&kill, data, sizeof(kill));
        if (kill > 1) return kAudioUnitErr_InvalidPropertyValue;
        unit.setKillDry(kill != 0);
        return noErr;
    }
#if defined(LEX480_PITCH_FADERS) || defined(LEX480_DOPPLER_FADERS)
    if (property == lex480::larcActionProperty) {
        UInt32 pressed;
        std::memcpy(&pressed, data, sizeof(pressed));
        if (pressed != 1) return kAudioUnitErr_InvalidPropertyValue;
        if (!unit.queueAction()) return kAudioUnitErr_CannotDoInCurrentContext;
        return noErr;
    }
#endif
#ifdef LEX480_EXTERNAL_ROM
    if (property == lex480::romSourceProperty) {
        CFStringRef path;
        std::memcpy(&path, data, sizeof(path));
        std::array<char, 16384> utf8{};
        if (!path || CFGetTypeID(path) != CFStringGetTypeID() ||
            !CFStringGetCString(path, utf8.data(), utf8.size(), kCFStringEncodingUTF8) || utf8[0] != '/')
            return kAudioUnitErr_InvalidPropertyValue;
        try {
            return unit.bank.requestRom(utf8.data()) ? OSStatus{noErr} : OSStatus{kAudioUnitErr_CannotDoInCurrentContext};
        } catch (const std::exception&) {
            return kAudio_MemFullError;
        }
    }
#endif
    if (property == kAudioUnitProperty_PresentPreset) {
        const auto& requested = *static_cast<const AUPreset*>(data);
        if (requested.presetNumber < 0) {
            if (!requested.presetName || CFGetTypeID(requested.presetName) != CFStringGetTypeID())
                return kAudioUnitErr_InvalidPropertyValue;
            unit.host.userPreset.set(requested, unit.bank);
            unit.host.observers.changed(unit.host.owner, kAudioUnitProperty_PresentPreset);
            return noErr;
        }
        const auto* preset = factory::find(requested.presetNumber);
        if (!preset) return kAudioUnitErr_InvalidPropertyValue;
        const auto i = static_cast<unsigned>(preset - factory::presets.data());
        return unit.selectProgram(i, controlScheduler(unit.host.rendering), true, [&unit] { unit.host.notify(); })
            ? OSStatus{noErr} : OSStatus{kAudioUnitErr_FailedInitialization};
    }
#endif
    if (property == kAudioUnitProperty_SetRenderCallback) {
        AURenderCallbackStruct callback;
        std::memcpy(&callback, data, sizeof(callback));
        unit.host.pull.store(callback, std::memory_order_release);
        return noErr;
    }
    if (property == kAudioUnitProperty_MakeConnection) {
        const auto& connection = *static_cast<const AudioUnitConnection*>(data);
        if (connection.destInputNumber != 0) return kAudioUnitErr_InvalidElement;
        AURenderCallbackStruct pull{};
        if (connection.sourceAudioUnit) {
            AudioStreamBasicDescription source{};
            UInt32 bytes = sizeof(source);
            const auto result = AudioUnitGetProperty(connection.sourceAudioUnit, kAudioUnitProperty_StreamFormat,
                kAudioUnitScope_Output, connection.sourceOutputNumber, &source, &bytes);
            if (result) return result;
            if (!validFormat(source)) return kAudioUnitErr_FormatNotSupported;
            const auto& current = unit.host.input;
            if (current.mSampleRate != source.mSampleRate || current.mFormatFlags != source.mFormatFlags) {
#ifdef LEX480_EXTERNAL_ROM
                if (unit.bank.started()) return kAudioUnitErr_Initialized;
#else
                if (unit.boards[0].engine) return kAudioUnitErr_Initialized;
#endif
                unit.host.input = source;
            }
            unit.host.connection.store(connection, std::memory_order_release);
            pull = {pullConnectedUnit, &unit.host};
        }
        unit.host.pull.store(pull, std::memory_order_release);
#ifdef LEX480_FACTORY_REVERBS
        unit.host.observers.changed(unit.host.owner, kAudioUnitProperty_MakeConnection, kAudioUnitScope_Input);
#endif
        return noErr;
    }
#ifdef LEX480_EXTERNAL_ROM
    if (unit.bank.started()) return kAudioUnitErr_Initialized;
#else
    if (unit.boards[0].engine) return kAudioUnitErr_Initialized;
#endif
    if (property == kAudioUnitProperty_StreamFormat) {
        AudioStreamBasicDescription proposed;
        std::memcpy(&proposed, data, size);
        if (!validFormat(proposed)) return kAudioUnitErr_FormatNotSupported;
        (scope == kAudioUnitScope_Input ? unit.host.input : unit.host.output[element]) = proposed;
    } else if (property == kAudioUnitProperty_SampleRate) {
        double rate;
        std::memcpy(&rate, data, size);
        if (!lex480::au_rate::HostSampleRate::supports(rate)) return kAudioUnitErr_FormatNotSupported;
        if (global(scope)) {
            unit.host.input.mSampleRate = rate;
            for (auto& output : unit.host.output) output.mSampleRate = rate;
        } else {
            (scope == kAudioUnitScope_Input ? unit.host.input : unit.host.output[element]).mSampleRate = rate;
        }
    } else if (property == kAudioUnitProperty_ElementCount) {
        const auto count = *static_cast<const UInt32*>(data);
        if (count < 1 || count > unit.host.output.size()) return kAudioUnitErr_InvalidPropertyValue;
        unit.host.outputCount = count;
        unit.host.cachedFrames = 0;
    } else if (property == kAudioUnitProperty_MaximumFramesPerSlice) {
        UInt32 frames;
        std::memcpy(&frames, data, size);
        if (frames == 0 || frames > maxHostFrames) return kAudioUnitErr_TooManyFramesToProcess;
#ifdef LEX480_FACTORY_REVERBS
        const auto changed = unit.host.limit != frames;
#endif
        unit.host.limit = frames;
#ifdef LEX480_FACTORY_REVERBS
        if (changed) unit.host.observers.changed(unit.host.owner, kAudioUnitProperty_MaximumFramesPerSlice);
#endif
    }
    return noErr;
}

OSStatus getParameter(void* instance, AudioUnitParameterID id, AudioUnitScope scope, AudioUnitElement element,
                      AudioUnitParameterValue* result) {
    const auto& unit = *static_cast<Unit*>(instance);
    if (!global(scope) || element != 0 || !result) return kAudioUnitErr_InvalidParameter;
#ifdef LEX480_FACTORY_REVERBS
    if (id == larc::globalMix) {
        *result = static_cast<float>(unit.wetMix.load(std::memory_order_relaxed));
        return noErr;
    }
#endif
    if (!unit.hasFader(id)) return kAudioUnitErr_InvalidParameter;
    const auto word = unit.publicWord(id);
    *result = larc::auValue(id, word);
    return noErr;
}

OSStatus schedule(void* instance, const AudioUnitParameterEvent* events, UInt32 count);

OSStatus setParameter(void* instance, AudioUnitParameterID id, AudioUnitScope scope, AudioUnitElement element,
                      AudioUnitParameterValue value, UInt32 offset) {
    auto& unit = *static_cast<Unit*>(instance);
    if (!global(scope) || element != 0) return kAudioUnitErr_InvalidParameter;
    if (offset != 0) {
        AudioUnitParameterEvent event{};
        event.scope = scope;
        event.element = element;
        event.parameter = id;
        event.eventType = kParameterEvent_Immediate;
        event.eventValues.immediate = {offset, value};
        return schedule(instance, &event, 1);
    }
#ifdef LEX480_FACTORY_REVERBS
    if (id == larc::globalMix) {
        const auto percent = larc::wetMixWord(value);
        if (percent == larc::invalid) return kAudioUnitErr_InvalidParameterValue;
        unit.wetMix.store(percent, std::memory_order_relaxed);
        return noErr;
    }
#endif
    if (!larc::isControl(id)) return kAudioUnitErr_InvalidParameter;
    const auto route = unit.routing.load();
    const auto machine = unit.machineFor(id, route);
    const auto token = unit.tokenForMachine(machine);
    if (!unit.hasFader(machine, id)) return kAudioUnitErr_InvalidParameter;
    const auto word = auParameterWord(unit, machine, id, value);
    if (word == larc::invalid) return kAudioUnitErr_InvalidParameterValue;
#ifdef LEX480_FACTORY_REVERBS
    if (id == program) {
        // Only a main control thread may perform synchronous preset preparation.
        return unit.selectProgram(word, unit.programDestination(word, route), route.mode,
                                  pthread_main_np() && controlScheduler(unit.host.rendering), false,
                                  [&unit] { unit.host.notify(); }) ? OSStatus{noErr} : OSStatus{kAudioUnitErr_FailedInitialization};
    }
#endif
    unit.setWord(machine, id, word, token);
    return noErr;
}

OSStatus schedule(void* instance, const AudioUnitParameterEvent* events, UInt32 count) {
    auto& unit = *static_cast<Unit*>(instance);
    if (count > unit.scheduled.size() - unit.scheduledCount || (count && !events)) return kAudioUnitErr_InvalidParameter;
    const auto route = unit.routing.load();
    std::array<ScheduledEdit, maxScheduled> staged;
    for (unsigned i = 0; i < count; ++i) {
        const auto& event = events[i];
        if (!global(event.scope) || event.element != 0 || event.eventType != kParameterEvent_Immediate ||
            event.eventValues.immediate.bufferOffset >= unit.host.limit) return kAudioUnitErr_InvalidParameter;
        const auto id = event.parameter;
        const auto engineOffset = static_cast<unsigned>(unit.host.mainRate.eventFrame(
            unit.host.mainRate.eventTime(event.eventValues.immediate.bufferOffset)));
#ifdef LEX480_FACTORY_REVERBS
        if (id == larc::globalMix) {
            const auto percent = larc::wetMixWord(event.eventValues.immediate.value);
            if (percent == larc::invalid) return kAudioUnitErr_InvalidParameterValue;
            staged[i] = {engineOffset, id, percent, 0, 0};
            continue;
        }
#endif
        if (!larc::isControl(id)) return kAudioUnitErr_InvalidParameter;
        unsigned machine = unit.machineFor(id, route);
        if (!unit.hasFader(machine, id)) return kAudioUnitErr_InvalidParameter;
        const auto word = auParameterWord(unit, machine, id, event.eventValues.immediate.value);
        if (word == larc::invalid) return kAudioUnitErr_InvalidParameterValue;
#ifdef LEX480_FACTORY_REVERBS
        if (id == program) machine = unit.programDestination(word, route);
#endif
        staged[i] = {engineOffset, id, word, machine, unit.tokenForMachine(machine)};
    }
    for (unsigned i = 0; i < count; ++i) {
        const auto& edit = staged[i];
        unsigned position = unit.scheduledCount++;
        while (position > 0 && unit.scheduled[position - 1].offset > edit.offset) {
            unit.scheduled[position] = unit.scheduled[position - 1];
            --position;
        }
        unit.scheduled[position] = edit;
    }
    return noErr;
}

bool planar(AudioStreamBasicDescription stream) {
    return (stream.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;
}

bool validBuffers(const AudioBufferList* buffers, const AudioStreamBasicDescription& formatInfo, unsigned frames) {
    if (!buffers || buffers->mNumberBuffers != (planar(formatInfo) ? 2u : 1u)) return false;
    for (unsigned i = 0; i < buffers->mNumberBuffers; ++i) {
        const auto& plane = buffers->mBuffers[i];
        if (plane.mNumberChannels != (planar(formatInfo) ? 1u : 2u) ||
            plane.mDataByteSize < frames * formatInfo.mBytesPerFrame || !plane.mData) return false;
    }
    return true;
}

bool sameRenderTime(const AudioTimeStamp& a, const AudioTimeStamp& b) noexcept {
    const auto shared = a.mFlags & b.mFlags;
    if (shared & kAudioTimeStampSampleTimeValid) return a.mSampleTime == b.mSampleTime;
    return (shared & kAudioTimeStampHostTimeValid) && a.mHostTime == b.mHostTime;
}

OSStatus renderEngineBuses(Unit& unit, lex480::Routing route, const float* left, const float* right,
                           unsigned stride, unsigned frames, float* main, float* aux, float* dryGain = nullptr,
                           [[maybe_unused]] bool bypass = false) {
#ifdef LEX480_FACTORY_REVERBS
    const bool killDry = unit.dryKilled();
    adoptPrograms(unit);
#endif
#ifdef LEX480_EXTERNAL_ROM
    if (!unit.boards[0].engine || !unit.boards[1].engine) {
        unit.scheduledCount = 0;
        for (unsigned i = 0; i < frames; ++i) {
            if (dryGain) {
                aux[2*i] = main[2*i] = aux[2*i+1] = main[2*i+1] = 0.0f;
                dryGain[i] = 1.0f;
                continue;
            }
            auto saved = unit.delayedDry(left[i * stride], right[i * stride], route.mode);
#ifdef LEX480_FACTORY_REVERBS
            if (killDry && !bypass) saved = {};
#endif
            aux[2*i] = main[2*i] = saved[0];
            aux[2*i+1] = main[2*i+1] = saved[1];
        }
        return noErr;
    }
#endif
    for (unsigned i = 0; i < frames; ++i) {
        unit.pcmIn[2*i] = pcm(left[i * stride]);
        unit.pcmIn[2*i+1] = pcm(right[i * stride]);
    }
    if (frames && !renderAudio(unit, frames, route.mode)) return kAudioUnitErr_CannotDoInCurrentContext;
#ifdef LEX480_FACTORY_REVERBS
    for (unsigned i = 0; i < frames; ++i) {
        const auto result = mixOutput(unit, route, unit.host.outputCount == 2, killDry, i,
                                      dryGain ? 0.0f : left[i * stride], dryGain ? 0.0f : right[i * stride], bypass);
        if (dryGain) dryGain[i] = 1.0f - unit.outputMix.gain;
        main[2*i] = result.main[0];
        main[2*i+1] = result.main[1];
        aux[2*i] = result.aux[0];
        aux[2*i+1] = result.aux[1];
    }
#else
    for (unsigned i = 0; i < 2 * frames; ++i) {
        main[i] = monitorSample(unit.pcmOut[i], unit.pcmAux[i], route, unit.host.outputCount == 2);
        aux[i] = unit.pcmAux[i] / pcmScale;
    }
    if (dryGain) std::fill_n(dryGain, frames, 0.0f);
#endif
    return noErr;
}

OSStatus renderBuses(Unit& unit, AudioUnitRenderActionFlags flags, const AudioTimeStamp& timestamp, UInt32 frames) {
    const auto pull = unit.host.pull.load(std::memory_order_acquire);
    if (!pull.inputProc) return kAudioUnitErr_NoConnection;
    const bool separate = planar(unit.host.input);
    AudioBuffers input{separate ? 2u : 1u, {
        {separate ? 1u : 2u, frames * unit.host.input.mBytesPerFrame, unit.host.inputSamples.data()},
        {1, frames * static_cast<UInt32>(sizeof(float)), unit.host.inputSamples.data() + maxHostFrames},
    }};
    flags &= ~kAudioUnitRenderAction_OutputIsSilence;
    const auto pulled = pull.inputProc(pull.inputProcRefCon, &flags, &timestamp, 0, frames, input.list());
    if (pulled) return pulled;
    if (!validBuffers(input.list(), unit.host.input, frames)) return kAudioUnitErr_FormatNotSupported;
    const auto* left = static_cast<const float*>(input.buffers[0].mData);
    const auto* right = separate ? static_cast<const float*>(input.buffers[1].mData) : left + 1;
    const unsigned stride = separate ? 1 : 2;
    const auto route = unit.routing.load();
#ifdef LEX480_FACTORY_REVERBS
    const bool bypass = unit.host.bypassed.load(std::memory_order_relaxed);
#else
    constexpr bool bypass = false;
#endif
    auto& main = unit.host.renderCache[0];
    auto& aux = unit.host.renderCache[1];
    if (unit.host.input.mSampleRate == sampleRate) {
        for (unsigned offset = 0; offset < frames;) {
            const auto count = std::min(frames - offset, maxFrames);
            if (const auto status = renderEngineBuses(unit, route, left + offset * stride, right + offset * stride,
                                                     stride, count, main.data() + 2 * offset, aux.data() + 2 * offset,
                                                     nullptr, bypass))
                return status;
            offset += count;
        }
        return noErr;
    }
    auto& mainRate = unit.host.mainRate;
    auto& auxRate = unit.host.auxRate;
    const bool hasAuxBus = unit.host.outputCount == 2;
    const auto engineDelay = lex480::latency(route.mode);
    using lex480::au_rate::StereoInput;
    using lex480::au_rate::StereoOutput;
    const auto asInput = [](const auto& data) { return StereoInput{data.data(), data.data()+1, 2}; };
    const auto asOutput = [](auto& data) { return StereoOutput{data.data(), data.data()+1, 2}; };
    const auto src = StereoInput{left, right, stride};
    auto& engineIn = unit.host.bridge[0];
    auto& engineMain = unit.host.bridge[1];
    auto& engineAux = unit.host.bridge[2];
    auto& engineGain = unit.host.engineGain;
    auto& hostGain = unit.host.hostGain;
    for (unsigned offset = 0; offset < frames;) {
        const auto count = std::min(frames - offset, mainRate.chunkSize());
        const auto converted = mainRate.convertInput(src, offset, count, asOutput(engineIn));
        if (const auto status = renderEngineBuses(unit, route, engineIn.data(), engineIn.data()+1, 2, converted,
                                                 engineMain.data(), engineAux.data(), engineGain.data()))
            return status;
        mainRate.convertOutput(asInput(engineMain), asOutput(main), offset, count, engineDelay);
        // The bus count is fixed until reinitialization resets the converters.
        if (hasAuxBus) auxRate.convertOutput(asInput(engineAux), asOutput(aux), offset, count, engineDelay);
        unit.host.gainRate.convertOutput({engineGain.data()}, {hostGain.data()}, 0, count, engineDelay);
#ifdef LEX480_FACTORY_REVERBS
        const bool killed = unit.dryKilled();
#else
        const bool killed = false;
#endif
#ifdef LEX480_EXTERNAL_ROM
        const bool empty = !unit.boards[0].engine || !unit.boards[1].engine;
#else
        const bool empty = false;
#endif
        // The global mix is outside the 48 kHz processor: delay pristine
        // host-rate dry by the reported latency and resample only the wet buses
        // and the envelope of their complementary dry gain.
        const auto hostDelay = mainRate.latency(engineDelay);
        for (unsigned i = 0; i < count; ++i) {
            const auto dry = mainRate.delayedDry(src[offset+i], hostDelay);
            const auto j = 2 * (offset + i);
            if (bypass) {
                main[j] = aux[j] = dry[0];
                main[j+1] = aux[j+1] = dry[1];
                continue;
            }
            auto gain = killed ? 0.0f : empty ? 1.0f : std::clamp(hostGain[i], 0.0f, 1.0f);
            if (gain > 1.0f - 0.000002f) gain = 1.0f;
            main[j] += gain * dry[0]; main[j+1] += gain * dry[1];
            if (hasAuxBus) {
                aux[j] += gain * dry[0]; aux[j+1] += gain * dry[1];
            }
        }
        offset += count;
    }
    return noErr;
}

OSStatus renderOutput(Unit& unit, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* timestamp,
                      UInt32 element, UInt32 frames, AudioBufferList* output) {
#ifdef LEX480_EXTERNAL_ROM
    if (!unit.bank.started()) return kAudioUnitErr_Uninitialized;
#else
    if (!unit.boards[0].engine) return kAudioUnitErr_Uninitialized;
#endif
    if (element >= unit.host.outputCount) return kAudioUnitErr_InvalidElement;
    if (frames == 0 || frames > unit.host.limit) return kAudioUnitErr_TooManyFramesToProcess;
    const auto outputFormat = unit.host.output[element];
    const bool separate = planar(outputFormat);
    if (output->mNumberBuffers != (separate ? 2u : 1u)) return kAudioUnitErr_FormatNotSupported;
    for (unsigned i = 0; i < output->mNumberBuffers; ++i) {
        auto& plane = output->mBuffers[i];
        if (!plane.mData)
            plane = {separate ? 1u : 2u, frames * outputFormat.mBytesPerFrame,
                     unit.host.outputSamples[element].data() + i * maxHostFrames};
    }
    if (!validBuffers(output, outputFormat, frames)) return kAudioUnitErr_FormatNotSupported;

    // AU hosts pull each output bus separately. Advance both engines once
    // and share the rendered block with either order of timestamped pulls.
    const bool usesCache = unit.host.outputCount == 2;
    if (usesCache && !(timestamp->mFlags & (kAudioTimeStampSampleTimeValid | kAudioTimeStampHostTimeValid)))
        return kAudioUnitErr_InvalidPropertyValue;
    if (!usesCache || frames != unit.host.cachedFrames || !sameRenderTime(*timestamp, unit.host.cachedTime)) {
        unit.host.cachedFrames = 0;
        if (const auto status = renderBuses(unit, *flags, *timestamp, frames)) return status;
        unit.host.cachedTime = *timestamp;
        unit.host.cachedFrames = frames;
    }
    const auto& buffer = unit.host.renderCache[element];
    auto* outL = static_cast<float*>(output->mBuffers[0].mData);
    auto* outR = separate ? static_cast<float*>(output->mBuffers[1].mData) : outL + 1;
    const unsigned stride = separate ? 1 : 2;
    bool silence = true;
    for (unsigned i = 0; i < frames; ++i) {
        outL[i * stride] = buffer[2*i];
        outR[i * stride] = buffer[2*i+1];
        silence &= (buffer[2*i] == 0 && buffer[2*i+1] == 0);
    }
    if (silence) *flags |= kAudioUnitRenderAction_OutputIsSilence;
    else *flags &= ~kAudioUnitRenderAction_OutputIsSilence;
    for (unsigned i = 0; i < output->mNumberBuffers; ++i)
        output->mBuffers[i].mDataByteSize = frames * outputFormat.mBytesPerFrame;
    return noErr;
}

OSStatus render(void* instance, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* timestamp,
                UInt32 element, UInt32 frames, AudioBufferList* output) {
    if (!flags || !timestamp || !output) return kAudioUnitErr_NoConnection;
    auto& unit = *static_cast<Unit*>(instance);
#ifdef LEX480_FACTORY_REVERBS
    RenderScope rendering(unit.host.rendering);
    if (!rendering.entered) return kAudioUnitErr_CannotDoInCurrentContext;
#endif
    auto& notifications = unit.host.renderNotifications;
    notifications.call(*flags | kAudioUnitRenderAction_PreRender, timestamp, element, frames, output);
    const auto status = renderOutput(unit, flags, timestamp, element, frames, output);
    auto post = *flags | kAudioUnitRenderAction_PostRender;
    if (status) post |= kAudioUnitRenderAction_PostRenderError;
    notifications.call(post, timestamp, element, frames, output);
    return status;
}

OSStatus reset(void* instance, AudioUnitScope scope, AudioUnitElement element) {
    if (!global(scope) && !bus(scope)) return kAudioUnitErr_InvalidScope;
    auto& unit = *static_cast<Unit*>(instance);
    if (element >= (scope == kAudioUnitScope_Output ? unit.host.outputCount : 1)) return kAudioUnitErr_InvalidElement;
    unit.clearAudio();
    unit.host.cachedFrames = 0;
    unit.host.mainRate.reset();
    unit.host.auxRate.reset();
    unit.host.gainRate.reset();
#ifdef LEX480_FACTORY_REVERBS
    const float initialDry = 1.0f - static_cast<float>(unit.wetMix.load(std::memory_order_relaxed)) / larc::fullWet;
    unit.host.gainRate.primeOutput({initialDry});
#endif
    return noErr;
}

AudioComponentMethod lookup(SInt16 selector) {
    switch (selector) {
#ifdef LEX480_FACTORY_REVERBS
    case kAudioUnitAddPropertyListenerSelect: return reinterpret_cast<AudioComponentMethod>(addListener);
    case kAudioUnitRemovePropertyListenerSelect: return reinterpret_cast<AudioComponentMethod>(removeListener);
    case kAudioUnitRemovePropertyListenerWithUserDataSelect: return reinterpret_cast<AudioComponentMethod>(removeListenerData);
#endif
    case kAudioUnitInitializeSelect: return reinterpret_cast<AudioComponentMethod>(initialize);
    case kAudioUnitUninitializeSelect: return reinterpret_cast<AudioComponentMethod>(uninitialize);
    case kAudioUnitGetPropertyInfoSelect: return reinterpret_cast<AudioComponentMethod>(propertyInfo);
    case kAudioUnitGetPropertySelect: return reinterpret_cast<AudioComponentMethod>(getProperty);
    case kAudioUnitSetPropertySelect: return reinterpret_cast<AudioComponentMethod>(setProperty);
    case kAudioUnitAddRenderNotifySelect: return reinterpret_cast<AudioComponentMethod>(addRenderNotify);
    case kAudioUnitRemoveRenderNotifySelect: return reinterpret_cast<AudioComponentMethod>(removeRenderNotify);
    case kAudioUnitGetParameterSelect: return reinterpret_cast<AudioComponentMethod>(getParameter);
    case kAudioUnitSetParameterSelect: return reinterpret_cast<AudioComponentMethod>(setParameter);
    case kAudioUnitScheduleParametersSelect: return reinterpret_cast<AudioComponentMethod>(schedule);
    case kAudioUnitRenderSelect: return reinterpret_cast<AudioComponentMethod>(render);
    case kAudioUnitResetSelect: return reinterpret_cast<AudioComponentMethod>(reset);
    default: return nullptr;
    }
}

} // namespace

extern "C" AudioComponentPlugInInterface* Lex480ProbeFactory(const AudioComponentDescription* description) {
    auto* unit = new (std::nothrow) Unit{};
    if (!unit) return nullptr;
    unit->host.interface = {open, close, lookup, nullptr};
    if (description) unit->host.description = *description;
    return &unit->host.interface;
}
