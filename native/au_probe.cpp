// Both firmware programs are prepared in Initialize. Render advances only
// the selected board. A program change discards the outgoing audio history.
#include "controller_api.hpp"
#include "factory_playback.hpp"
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
#include <new>

namespace {

using namespace lex480::playback;
#ifdef LEX480_FACTORY_REVERBS
struct RenderScope {
    std::atomic<pthread_t>& current;
    pthread_t before;
    explicit RenderScope(std::atomic<pthread_t>& thread)
        : current(thread), before(thread.exchange(pthread_self(), std::memory_order_acq_rel)) {}
    ~RenderScope() { current.store(before, std::memory_order_release); }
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
constexpr Float64 sampleRate = 48000;

struct AudioBuffers {
    UInt32 count;
    AudioBuffer buffers[2];
    AudioBufferList* list() { return reinterpret_cast<AudioBufferList*>(this); }
};
static_assert(offsetof(AudioBuffers, buffers) == offsetof(AudioBufferList, mBuffers));
static_assert(std::atomic<unsigned>::is_always_lock_free);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<AURenderCallbackStruct>::is_always_lock_free);

AudioStreamBasicDescription format(bool planar = true) {
    const UInt32 flags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked |
        (planar ? kAudioFormatFlagIsNonInterleaved : 0u);
    const UInt32 stride = planar ? sizeof(float) : 2 * sizeof(float);
    return {sampleRate, kAudioFormatLinearPCM, flags, stride, 1, stride, 2, 32, 0};
}

bool validFormat(AudioStreamBasicDescription proposed) {
    const auto expected = format((proposed.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0);
    return proposed.mSampleRate == expected.mSampleRate && proposed.mFormatID == expected.mFormatID &&
           proposed.mFormatFlags == expected.mFormatFlags && proposed.mBytesPerPacket == expected.mBytesPerPacket &&
           proposed.mFramesPerPacket == expected.mFramesPerPacket && proposed.mBytesPerFrame == expected.mBytesPerFrame &&
           proposed.mChannelsPerFrame == expected.mChannelsPerFrame && proposed.mBitsPerChannel == expected.mBitsPerChannel;
}

struct AUHost {
    AudioComponentPlugInInterface interface;
    std::atomic<AURenderCallbackStruct> pull{AURenderCallbackStruct{}};
    AudioStreamBasicDescription input = format();
    AudioStreamBasicDescription output = format();
    UInt32 limit = maxFrames;
    std::array<float, 2 * maxFrames> inputSamples, outputSamples;
#ifdef LEX480_FACTORY_REVERBS
    factory::Observers observers;
    AudioUnit owner = nullptr;
    std::atomic<pthread_t> rendering{nullptr};
    void notify() { observers.changed(owner); }
#endif
};
using Unit = lex480::playback::Playback<AUHost>;
static_assert(offsetof(Unit, host) == 0 && offsetof(AUHost, interface) == 0);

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
    unit.scheduledCount = 0;
#ifdef LEX480_PITCH_FADERS
    unit.pitchDisplay.store(0, std::memory_order_relaxed);
#endif
#if defined(LEX480_PITCH_FADERS) || defined(LEX480_DOPPLER_FADERS)
    unit.larcActionRequest.store(0, std::memory_order_relaxed);
#endif
#ifdef LEX480_EXTERNAL_ROM
    unit.dryHistory = {};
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
    try {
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
        for (auto id : parameters) unit.applied[id] = unit.factoryWord(id, unit.tokenFor(id));
        unit.active = unit.word(program);
    } catch (...) {
        uninitialize(instance);
        return kAudioUnitErr_FailedInitialization;
    }
    return noErr;
}

bool global(AudioUnitScope scope) { return scope == kAudioUnitScope_Global; }
bool bus(AudioUnitScope scope) { return scope == kAudioUnitScope_Input || scope == kAudioUnitScope_Output; }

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
    if (element != 0 && property != kAudioUnitProperty_ParameterInfo &&
        property != kAudioUnitProperty_ParameterValueStrings &&
        property != kAudioUnitProperty_DependentParameters) return kAudioUnitErr_InvalidElement;
    UInt32 bytes = 0;
    bool write = false;
    auto& unit = *static_cast<Unit*>(instance);
    switch (property) {
#ifdef LEX480_FACTORY_REVERBS
    case kAudioUnitProperty_FactoryPresets:
        if (global(scope)) bytes = sizeof(CFArrayRef);
        break;
    case kAudioUnitProperty_PresentPreset:
        if (global(scope)) { bytes = sizeof(AUPreset); write = true; }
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
    case kAudioUnitProperty_SampleRate:
        if (bus(scope) || global(scope)) bytes = sizeof(Float64);
        break;
    case kAudioUnitProperty_ElementCount:
        if (bus(scope) || global(scope)) bytes = sizeof(UInt32);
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
        if (global(scope)) bytes = sizeof(AUChannelInfo);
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
        std::array<AudioUnitParameterID, parameters.size()> visible;
        if (global(scope)) bytes = unit.listFaders(visible);
        break;
    }
    case kAudioUnitProperty_ParameterInfo:
        if (global(scope) && unit.hasFader(element)) bytes = sizeof(AudioUnitParameterInfo);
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

OSStatus getProperty(void* instance, AudioUnitPropertyID property, AudioUnitScope scope, AudioUnitElement element,
                     void* data, UInt32* size) {
    if (const auto status = propertyInfo(instance, property, scope, element, nullptr, nullptr)) return status;
    auto& unit = *static_cast<Unit*>(instance);
    switch (property) {
#ifdef LEX480_FACTORY_REVERBS
    case lex480::killDryProperty:
        return copyProperty(data, size, UInt32{unit.killDry.load(std::memory_order_relaxed)});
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
        const auto board = unit.word(program);
        state.token = unit.bank.desired(board);
        state.preset = factory::presets[factory::Bank::index(board, state.token)].au.presetNumber;
        state.killDry = unit.killDry.load(std::memory_order_relaxed);
#ifdef LEX480_PITCH_FADERS
        if (Unit::isPitch(board, state.token)) state.pitchSteps = unit.pitchSteps(state.token);
#endif
#ifdef LEX480_EXTERNAL_ROM
        state.romStatus = static_cast<UInt32>(unit.bank.romStatus());
        state.romReady = unit.bank.romReady();
#endif
        for (auto id : parameters) {
            const auto& c = larc::controls[id];
            if (c.board == board && factory::Bank::hasFader(c, state.token))
                state.words[id] = static_cast<UInt16>(unit.word(id, state.token));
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
        const auto board = unit.word(program);
        const auto& preset = factory::presets[factory::Bank::index(board, unit.bank.desired(board))].au;
        const auto status = copyProperty(data, size, preset);
        if (!status) CFRetain(preset.presetName);
        return status;
    }
#endif
    case kAudioUnitProperty_StreamFormat:
        return copyProperty(data, size, scope == kAudioUnitScope_Input ? unit.host.input : unit.host.output);
    case kAudioUnitProperty_SampleRate: return copyProperty(data, size, sampleRate);
    case kAudioUnitProperty_ElementCount: return copyProperty(data, size, UInt32{1});
    case kAudioUnitProperty_MaximumFramesPerSlice: return copyProperty(data, size, unit.host.limit);
    case kAudioUnitProperty_SetRenderCallback: return copyProperty(data, size, unit.host.pull.load(std::memory_order_acquire));
    case kAudioUnitProperty_InPlaceProcessing: return copyProperty(data, size, UInt32{0});
    case kAudioUnitProperty_SupportedNumChannels: return copyProperty(data, size, AUChannelInfo{2, 2});
    case kAudioUnitProperty_Latency: return copyProperty(data, size, 1.0 / sampleRate);
    case kAudioUnitProperty_TailTime: return copyProperty(data, size, tailSeconds(unit));
    case kAudioUnitProperty_ParameterList: {
        std::array<AudioUnitParameterID, parameters.size()> visible;
        const auto bytes = unit.listFaders(visible);
        if (!data || !size || *size < bytes) return kAudioUnitErr_InvalidPropertyValue;
        std::memcpy(data, visible.data(), bytes);
        *size = bytes;
        return noErr;
    }
    case kAudioUnitProperty_ParameterInfo: {
        AudioUnitParameterInfo info{};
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
        if (request.inID == 1) {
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
        if (!unit.hasFader(id)) return kAudioUnitErr_InvalidParameter;
        const auto word = text.inValue ? parameterWord(unit, id, *text.inValue) : unit.publicWord(id);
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
        if (!unit.hasFader(id)) return kAudioUnitErr_InvalidParameter;
        char text[64];
        if (!request.inString || !CFStringGetCString(request.inString, text, sizeof(text), kCFStringEncodingASCII))
            return kAudioUnitErr_InvalidParameterValue;
#ifdef LEX480_FACTORY_REVERBS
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
    if (property == lex480::killDryProperty) {
        UInt32 kill;
        std::memcpy(&kill, data, sizeof(kill));
        if (kill > 1) return kAudioUnitErr_InvalidPropertyValue;
        unit.killDry.store(kill != 0, std::memory_order_relaxed);
        return noErr;
    }
#if defined(LEX480_PITCH_FADERS) || defined(LEX480_DOPPLER_FADERS)
    if (property == lex480::larcActionProperty) {
        UInt32 pressed;
        std::memcpy(&pressed, data, sizeof(pressed));
        if (pressed != 1) return kAudioUnitErr_InvalidPropertyValue;
        const auto board = unit.word(program);
        const auto token = unit.bank.desired(board);
        if (!Unit::hasLarcAction(board, token)) return kAudioUnitErr_CannotDoInCurrentContext;
        unit.larcActionRequest.store(token, std::memory_order_release);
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
        const auto* preset = factory::find(static_cast<const AUPreset*>(data)->presetNumber);
        if (!preset) return kAudioUnitErr_InvalidPropertyValue;
        const auto i = static_cast<unsigned>(preset - factory::presets.data());
        return unit.bank.select(i, unit.values[program], controlScheduler(unit.host.rendering), true, [&unit] { unit.host.notify(); })
            ? OSStatus{noErr} : OSStatus{kAudioUnitErr_FailedInitialization};
    }
#endif
    if (property == kAudioUnitProperty_SetRenderCallback) {
        AURenderCallbackStruct callback;
        std::memcpy(&callback, data, sizeof(callback));
        unit.host.pull.store(callback, std::memory_order_release);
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
        (scope == kAudioUnitScope_Input ? unit.host.input : unit.host.output) = proposed;
    } else if (property == kAudioUnitProperty_MaximumFramesPerSlice) {
        UInt32 frames;
        std::memcpy(&frames, data, size);
        if (frames == 0 || frames > maxFrames) return kAudioUnitErr_TooManyFramesToProcess;
        unit.host.limit = frames;
    }
    return noErr;
}

bool validParameter(const Unit& unit, AudioUnitParameterID id, AudioUnitScope scope, AudioUnitElement element) {
    return global(scope) && element == 0 && unit.hasFader(id);
}

OSStatus getParameter(void* instance, AudioUnitParameterID id, AudioUnitScope scope, AudioUnitElement element,
                      AudioUnitParameterValue* result) {
    const auto& unit = *static_cast<Unit*>(instance);
    if (!validParameter(unit, id, scope, element) || !result) return kAudioUnitErr_InvalidParameter;
    const auto word = unit.publicWord(id);
    *result = larc::auValue(id, word);
    return noErr;
}

OSStatus setParameter(void* instance, AudioUnitParameterID id, AudioUnitScope scope, AudioUnitElement element,
                      AudioUnitParameterValue value, UInt32 offset) {
    auto& unit = *static_cast<Unit*>(instance);
    if (!validParameter(unit, id, scope, element) || offset != 0) return kAudioUnitErr_InvalidParameter;
    const auto word = parameterWord(unit, id, value);
    if (word == larc::invalid) return kAudioUnitErr_InvalidParameterValue;
#ifdef LEX480_FACTORY_REVERBS
    if (id == program) {
        // A host can also call SetParameter from an audio thread. Only the
        // main control thread may perform synchronous preset preparation.
        return unit.bank.select(word, unit.values[program], pthread_main_np() && controlScheduler(unit.host.rendering), false,
                                [&unit] { unit.host.notify(); }) ? OSStatus{noErr} : OSStatus{kAudioUnitErr_FailedInitialization};
    }
#endif
    unit.setWord(id, word, unit.tokenFor(id));
    return noErr;
}

OSStatus schedule(void* instance, const AudioUnitParameterEvent* events, UInt32 count) {
    auto& unit = *static_cast<Unit*>(instance);
    if (count > unit.scheduled.size() - unit.scheduledCount || (count && !events)) return kAudioUnitErr_InvalidParameter;
    for (unsigned i = 0; i < count; ++i) {
        const auto& event = events[i];
        if (!validParameter(unit, event.parameter, event.scope, event.element) || event.eventType != kParameterEvent_Immediate ||
            event.eventValues.immediate.bufferOffset >= unit.host.limit) return kAudioUnitErr_InvalidParameter;
        if (parameterWord(unit, event.parameter, event.eventValues.immediate.value) == larc::invalid)
            return kAudioUnitErr_InvalidParameterValue;
    }
    for (unsigned i = 0; i < count; ++i) {
        const auto& event = events[i].eventValues.immediate;
        const auto id = events[i].parameter;
        const ScheduledEdit edit{event.bufferOffset, id, parameterWord(unit, id, event.value), unit.tokenFor(id)};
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

OSStatus render(void* instance, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* timestamp,
                UInt32 element, UInt32 frames, AudioBufferList* output) {
    auto& unit = *static_cast<Unit*>(instance);
#ifdef LEX480_FACTORY_REVERBS
    RenderScope rendering(unit.host.rendering);
#endif
#ifdef LEX480_EXTERNAL_ROM
    if (!unit.bank.started()) return kAudioUnitErr_Uninitialized;
#else
    if (!unit.boards[0].engine) return kAudioUnitErr_Uninitialized;
#endif
    if (element != 0) return kAudioUnitErr_InvalidElement;
    if (frames == 0 || frames > unit.host.limit) return kAudioUnitErr_TooManyFramesToProcess;
    const auto pull = unit.host.pull.load(std::memory_order_acquire);
    if (!flags || !timestamp || !output || !pull.inputProc) return kAudioUnitErr_NoConnection;

    const bool separateInput = planar(unit.host.input);
    AudioBuffers input{separateInput ? 2u : 1u, {
        {separateInput ? 1u : 2u, frames * unit.host.input.mBytesPerFrame, unit.host.inputSamples.data()},
        {1, frames * static_cast<UInt32>(sizeof(float)), unit.host.inputSamples.data() + maxFrames},
    }};
    AudioUnitRenderActionFlags inputFlags = *flags & ~kAudioUnitRenderAction_OutputIsSilence;
    const auto pulled = pull.inputProc(pull.inputProcRefCon, &inputFlags, timestamp, 0, frames, input.list());
    if (pulled) return pulled;
    if (!validBuffers(input.list(), unit.host.input, frames)) return kAudioUnitErr_FormatNotSupported;
    const auto* left = static_cast<const float*>(input.buffers[0].mData);
    const auto* right = separateInput ? static_cast<const float*>(input.buffers[1].mData) : left + 1;
    const unsigned stride = separateInput ? 1 : 2;

    const bool separateOutput = planar(unit.host.output);
    if (output->mNumberBuffers != (separateOutput ? 2u : 1u)) return kAudioUnitErr_FormatNotSupported;
    for (unsigned i = 0; i < output->mNumberBuffers; ++i) {
        auto& plane = output->mBuffers[i];
        if (!plane.mData)
            plane = {separateOutput ? 1u : 2u, frames * unit.host.output.mBytesPerFrame,
                     unit.host.outputSamples.data() + i * maxFrames};
    }
    if (!validBuffers(output, unit.host.output, frames)) return kAudioUnitErr_FormatNotSupported;

#ifdef LEX480_FACTORY_REVERBS
    adoptPrograms(unit);
#endif
    auto* outL = static_cast<float*>(output->mBuffers[0].mData);
    auto* outR = separateOutput ? static_cast<float*>(output->mBuffers[1].mData) : outL + 1;
    const unsigned outStride = separateOutput ? 1 : 2;
    bool silence = true;
#ifdef LEX480_EXTERNAL_ROM
    if (!unit.boards[0].engine || !unit.boards[1].engine) {
        // Keep the advertised one-frame latency even before firmware is supplied.
        unit.scheduledCount = 0;
        for (unsigned i = 0; i < frames; ++i) {
            const auto saved = unit.dryHistory;
            unit.dryHistory = {left[i * stride], right[i * stride]};
            outL[i * outStride] = saved[0];
            outR[i * outStride] = saved[1];
            silence &= saved[0] == 0.0f && saved[1] == 0.0f;
        }
    } else
#endif
    {
        for (unsigned i = 0; i < frames; ++i) {
            unit.pcmIn[2 * i] = pcm(left[i * stride]);
            unit.pcmIn[2 * i + 1] = pcm(right[i * stride]);
        }
        if (!renderAudio(unit, frames)) return kAudioUnitErr_CannotDoInCurrentContext;
        for (unsigned i = 0; i < frames; ++i) {
            const auto l = unit.pcmOut[2 * i];
            const auto r = unit.pcmOut[2 * i + 1];
            outL[i * outStride] = l / pcmScale;
            outR[i * outStride] = r / pcmScale;
            silence &= (l == 0 && r == 0);
        }
    }
    if (silence) *flags |= kAudioUnitRenderAction_OutputIsSilence;
    else *flags &= ~kAudioUnitRenderAction_OutputIsSilence;
    for (unsigned i = 0; i < output->mNumberBuffers; ++i)
        output->mBuffers[i].mDataByteSize = frames * unit.host.output.mBytesPerFrame;
    return noErr;
}

OSStatus reset(void* instance, AudioUnitScope scope, AudioUnitElement element) {
    if (!global(scope) && !bus(scope)) return kAudioUnitErr_InvalidScope;
    if (element != 0) return kAudioUnitErr_InvalidElement;
    auto& unit = *static_cast<Unit*>(instance);
    auto& board = unit.boards[unit.active];
    if (board.engine && !board.first) lex480_controller_clear_audio(board.engine);
    unit.scheduledCount = 0;
#ifdef LEX480_EXTERNAL_ROM
    unit.dryHistory = {};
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
    case kAudioUnitGetParameterSelect: return reinterpret_cast<AudioComponentMethod>(getParameter);
    case kAudioUnitSetParameterSelect: return reinterpret_cast<AudioComponentMethod>(setParameter);
    case kAudioUnitScheduleParametersSelect: return reinterpret_cast<AudioComponentMethod>(schedule);
    case kAudioUnitRenderSelect: return reinterpret_cast<AudioComponentMethod>(render);
    case kAudioUnitResetSelect: return reinterpret_cast<AudioComponentMethod>(reset);
    default: return nullptr;
    }
}

} // namespace

extern "C" AudioComponentPlugInInterface* Lex480ProbeFactory(const AudioComponentDescription*) {
    auto* unit = new (std::nothrow) Unit{};
    if (!unit) return nullptr;
    unit->host.interface = {open, close, lookup, nullptr};
    return &unit->host.interface;
}
