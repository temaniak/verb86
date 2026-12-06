// Register only in this smoke-test process. No Audio Unit scan or device I/O.
#include "controller_api.hpp"
#include "preset_browser.hpp"
#include "verb86_session_fixture.hpp"

#include <AudioToolbox/AudioToolbox.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <dlfcn.h>
#include <fstream>
#include <iostream>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <time.h>
#include <vector>
#ifdef LEX480_PROFILE_BLOCKS
#include "au_block_profile.hpp"
#endif

namespace {

constexpr unsigned maxFrames = 512;
// Capture the Hall's full 65.39 s RT Mid range after a short stimulus.
constexpr unsigned maxFixtureFrames = 48000 * 70;
constexpr float pcmScale = 1 << 17;

constexpr UInt32 code(char a, char b, char c, char d) {
    return (UInt32{static_cast<unsigned char>(a)} << 24) | (UInt32{static_cast<unsigned char>(b)} << 16) |
           (UInt32{static_cast<unsigned char>(c)} << 8) | UInt32{static_cast<unsigned char>(d)};
}

void check(OSStatus status, const char* operation) {
    if (status) throw std::runtime_error(std::string(operation) + " returned " + std::to_string(status));
}

struct AudioBuffers {
    UInt32 count;
    AudioBuffer buffers[2];
    AudioBufferList* list() { return reinterpret_cast<AudioBufferList*>(this); }
};

struct Fixture {
    std::vector<std::int32_t> samples;
    std::vector<Lex480Edit> edits;

    explicit Fixture(const char* path) {
        std::ifstream file(path, std::ios::binary);
        std::uint32_t frames = 0, events = 0;
        if (!file.read(reinterpret_cast<char*>(&frames), 4) || !file.read(reinterpret_cast<char*>(&events), 4) ||
            frames == 0 || frames > maxFixtureFrames || events > 512) throw std::runtime_error("Invalid smoke fixture header");
        samples.resize(2 * frames);
        edits.resize(events);
        if (!file.read(reinterpret_cast<char*>(samples.data()), samples.size() * sizeof(samples[0])) ||
            !file.read(reinterpret_cast<char*>(edits.data()), edits.size() * sizeof(edits[0])))
            throw std::runtime_error("Truncated smoke fixture");
    }

    unsigned frames() const { return static_cast<unsigned>(samples.size() / 2); }
};

class ProbeInstance {
public:
    ProbeInstance(AudioComponentFactoryFunction factory, const AudioComponentDescription& desc, bool installed)
        : systemLookup(installed) {
        const auto component = installed ? AudioComponentFindNext(nullptr, &desc) :
            AudioComponentRegister(&desc, CFSTR("Local DSP: 480L Hall and Delay"), 0x10300, factory);
        if (component) {
            check(AudioComponentInstanceNew(component, &registered), "AudioComponentInstanceNew");
        } else {
            if (installed) throw std::runtime_error("Shared AU lookup returned no matching component");
            direct = factory(&desc);
            if (!direct) throw std::runtime_error("Bundle factory failed");
            // This bundle's Open does not dereference the host token.
            check(direct->Open(direct, reinterpret_cast<AudioComponentInstance>(direct)), "Factory Open");
        }
    }

    ~ProbeInstance() {
        if (registered) AudioComponentInstanceDispose(registered);
        if (direct) direct->Close(direct);
    }

    const char* route() const {
        if (systemLookup) return "system-registration";
        return registered ? "component-registration" : "direct-factory";
    }

    OSStatus setProperty(AudioUnitPropertyID p, AudioUnitScope scope, const void* data, UInt32 bytes) {
        using Function = OSStatus (*)(void*, AudioUnitPropertyID, AudioUnitScope, AudioUnitElement, const void*, UInt32);
        return registered ? AudioUnitSetProperty(registered, p, scope, 0, data, bytes) :
            call<Function>(kAudioUnitSetPropertySelect, p, scope, 0, data, bytes);
    }

    OSStatus getProperty(AudioUnitPropertyID property, void* value, UInt32* bytes, AudioUnitElement element = 0) {
        using Function = OSStatus (*)(void*, AudioUnitPropertyID, AudioUnitScope, AudioUnitElement, void*, UInt32*);
        return registered ? AudioUnitGetProperty(registered, property, kAudioUnitScope_Global, element, value, bytes) :
            call<Function>(kAudioUnitGetPropertySelect, property, kAudioUnitScope_Global, element, value, bytes);
    }

    OSStatus setParameter(AudioUnitParameterID id, float value) {
        using Function = OSStatus (*)(void*, AudioUnitParameterID, AudioUnitScope, AudioUnitElement, float, UInt32);
        return registered ? AudioUnitSetParameter(registered, id, kAudioUnitScope_Global, 0, value, 0) :
            call<Function>(kAudioUnitSetParameterSelect, id, kAudioUnitScope_Global, 0, value, 0);
    }

    OSStatus addObserver(AudioUnitPropertyID property, AudioUnitPropertyListenerProc proc, void* ref) {
        return registered ? AudioUnitAddPropertyListener(registered, property, proc, ref) :
            call<AudioUnitAddPropertyListenerProc>(kAudioUnitAddPropertyListenerSelect, property, proc, ref);
    }

    OSStatus removeObserver(AudioUnitPropertyID property, AudioUnitPropertyListenerProc proc, void* ref) {
        return registered ? AudioUnitRemovePropertyListenerWithUserData(registered, property, proc, ref) :
            call<AudioUnitRemovePropertyListenerWithUserDataProc>(kAudioUnitRemovePropertyListenerWithUserDataSelect, property, proc, ref);
    }

    OSStatus getParameter(AudioUnitParameterID id, float* value) {
        using Function = OSStatus (*)(void*, AudioUnitParameterID, AudioUnitScope, AudioUnitElement, float*);
        return registered ? AudioUnitGetParameter(registered, id, kAudioUnitScope_Global, 0, value) :
            call<Function>(kAudioUnitGetParameterSelect, id, kAudioUnitScope_Global, 0, value);
    }
    OSStatus initialize() {
        return registered ? AudioUnitInitialize(registered) : call<OSStatus (*)(void*)>(kAudioUnitInitializeSelect);
    }

    OSStatus uninitialize() {
        return registered ? AudioUnitUninitialize(registered) : call<OSStatus (*)(void*)>(kAudioUnitUninitializeSelect);
    }

    OSStatus reset() {
        using Function = OSStatus (*)(void*, AudioUnitScope, AudioUnitElement);
        return registered ? AudioUnitReset(registered, kAudioUnitScope_Global, 0) :
            call<Function>(kAudioUnitResetSelect, kAudioUnitScope_Global, 0);
    }

    OSStatus schedule(const AudioUnitParameterEvent* events, UInt32 count) {
        using Function = OSStatus (*)(void*, const AudioUnitParameterEvent*, UInt32);
        return registered ? AudioUnitScheduleParameters(registered, events, count) :
            call<Function>(kAudioUnitScheduleParametersSelect, events, count);
    }

    OSStatus render(AudioUnitRenderActionFlags* flags, const AudioTimeStamp* timestamp, UInt32 frames, AudioBufferList* b,
                    AudioUnitElement bus = 0) {
        using Function = OSStatus (*)(void*, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32, AudioBufferList*);
        return registered ? AudioUnitRender(registered, flags, timestamp, bus, frames, b) :
            call<Function>(kAudioUnitRenderSelect, flags, timestamp, bus, frames, b);
    }

private:
    template<typename Function, typename... Args>
    OSStatus call(SInt16 selector, Args... args) {
        const auto method = direct->Lookup(selector);
        return method ? reinterpret_cast<Function>(method)(direct, args...) : OSStatus{kAudioUnitErr_InvalidProperty};
    }

    AudioUnit registered = nullptr;
    AudioComponentPlugInInterface* direct = nullptr;
    bool systemLookup;
};

void checkControls(ProbeInstance& unit) {
#ifdef LEX480_HALL_SIZE_CONTROL
    constexpr unsigned hallFaders = 24;
#else
    constexpr unsigned hallFaders = 23;
#endif
    std::array<AudioUnitParameterID, 1 + hallFaders + 21> ids{};
    UInt32 bytes = sizeof(ids);
    check(unit.getProperty(kAudioUnitProperty_ParameterList, ids.data(), &bytes), "ParameterList");
    auto sorted = ids;
    std::sort(sorted.begin(), sorted.end());
    if (bytes != sizeof(ids)) throw std::runtime_error("Wrong LARC control count");
    for (unsigned i = 0; i < sorted.size(); ++i)
        if (sorted[i] != i) throw std::runtime_error("Missing or repeated LARC parameter");
    const std::array<float, 13> defaults{24, 0, 26.04f, 2.19f, 126, 190, 32.03f, 25, 25, 300.01f, 600.03f, -30, 30};
    for (const auto id : ids) {
        AudioUnitParameterInfo info{};
        bytes = sizeof(info);
        check(unit.getProperty(kAudioUnitProperty_ParameterInfo, &info, &bytes, id), "ParameterInfo");
        float value;
        check(unit.getParameter(id, &value), "GetParameter");
        auto expected = kAudioUnitParameterUnit_Milliseconds;
        if (id == 1) expected = kAudioUnitParameterUnit_Indexed;
        if (id == 3) expected = kAudioUnitParameterUnit_Seconds;
        if (id == 4 || id == 5) expected = kAudioUnitParameterUnit_Generic;
        if (id == 7 || id == 8 || id >= 11) expected = kAudioUnitParameterUnit_Percent;
        if (value != info.defaultValue || (id < defaults.size() && (info.unit != expected || value != defaults[id])))
            throw std::runtime_error("Wrong parameter units or factory value");
    }
    if (ids.front() != 1) throw std::runtime_error("Program must precede the LARC pages");
    for (unsigned n = 1; n < ids.size(); ++n) {
        AudioUnitParameterInfo info{};
        bytes = sizeof(info);
        check(unit.getProperty(kAudioUnitProperty_ParameterInfo, &info, &bytes, ids[n]), "Clump ID");
        if (!(info.flags & kAudioUnitParameterFlag_HasClump) || info.clumpID != (n <= hallFaders ? 1u : 2u))
            throw std::runtime_error("Wrong LARC program grouping");
    }
    CFArrayRef names = nullptr;
    bytes = sizeof(names);
    check(unit.getProperty(kAudioUnitProperty_ParameterValueStrings, &names, &bytes, 1), "Program names");
    AudioUnitParameterInfo programInfo{};
    bytes = sizeof(programInfo);
    check(unit.getProperty(kAudioUnitProperty_ParameterInfo, &programInfo, &bytes, 1), "Program range");
    const bool legacy = programInfo.maxValue == 1;
    const bool match = names && CFArrayGetCount(names) == static_cast<CFIndex>(programInfo.maxValue)+1 &&
        CFEqual(CFArrayGetValueAtIndex(names, 0), legacy ? CFSTR("Large Hall 1.1") : CFSTR("1.1 LARGE HALL")) &&
        CFEqual(CFArrayGetValueAtIndex(names, 1), legacy ? CFSTR("Double Delay 6.2") : CFSTR("6.2 DOUBLE DELAY"));
    if (names) CFRelease(names);
    if (!match) throw std::runtime_error("Missing program names");
    AudioUnitParameterStringFromValue text{5, nullptr, nullptr};
    bytes = sizeof(text);
    check(unit.getProperty(kAudioUnitProperty_ParameterStringFromValue, &text, &bytes), "Spread display");
    const bool nativeSpread = text.outString && CFEqual(text.outString, CFSTR("179"));
    if (text.outString) CFRelease(text.outString);
    if (!nativeSpread) throw std::runtime_error("Hall Spread must display 179 at factory word 190");
}

OSStatus pull(void* ref, AudioUnitRenderActionFlags*, const AudioTimeStamp* timestamp,
              UInt32, UInt32 frames, AudioBufferList* data) {
    const auto& source = *static_cast<const Fixture*>(ref);
    const auto start = static_cast<unsigned>(timestamp->mSampleTime);
    for (unsigned ch = 0; ch < 2; ++ch) {
        auto* output = static_cast<float*>(data->mBuffers[ch].mData);
        for (unsigned i = 0; i < frames; ++i) {
            const auto frame = start + i;
            output[i] = frame < source.frames() ? source.samples[2 * frame + ch] / pcmScale : 0;
        }
    }
    return noErr;
}

// Exercise the order used by Apple's validator. The original smoke render
// connected only before Initialize and disposed the instance after one pass.
void checkLifecycle(ProbeInstance& unit, unsigned block) {
    auto callback = [](void* ref, AudioUnitRenderActionFlags*, const AudioTimeStamp*,
                       UInt32, UInt32 frames, AudioBufferList* list) -> OSStatus {
        if (list->mNumberBuffers != 1 || list->mBuffers[0].mNumberChannels != 2)
            return kAudioUnitErr_FormatNotSupported;
        auto* samples = static_cast<float*>(list->mBuffers[0].mData);
        const float level = *static_cast<const float*>(ref);
        for (UInt32 i = 0; i < frames; ++i) {
            samples[2 * i] = (i % 16 < 8 ? level : -level);
            samples[2 * i + 1] = -samples[2 * i];
        }
        return noErr;
    };
    const AudioStreamBasicDescription interleaved{48000, kAudioFormatLinearPCM,
        kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked, 8, 1, 8, 2, 32, 0};
    for (auto scope : {kAudioUnitScope_Input, kAudioUnitScope_Output})
        check(unit.setProperty(kAudioUnitProperty_StreamFormat, scope, &interleaved, sizeof(interleaved)), "Stereo format");
    float level = 0.25f;
    AURenderCallbackStruct source{callback, &level};
    check(unit.setProperty(kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input,
                           &source, sizeof(source)), "Pre-init input");
    check(unit.initialize(), "Lifecycle Initialize");
    auto connect = [&](const AURenderCallbackStruct& input) {
        return unit.setProperty(kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, &input, sizeof(input));
    };
    const auto lateStatus = connect(source);
    AudioTimeStamp stamp{};
    stamp.mFlags = kAudioTimeStampSampleTimeValid;
    std::array<float, 2 * maxFrames> samples{};
    AudioBuffers output{1, {{2, block * static_cast<UInt32>(2 * sizeof(float)), samples.data()}, {}}};
    auto render = [&](AudioUnitRenderActionFlags& flags) {
        const auto status = unit.render(&flags, &stamp, block, output.list());
        stamp.mSampleTime += block;
        return status;
    };
    bool heard = false;
    for (unsigned i = 0; i < 8192; i += block) {
        AudioUnitRenderActionFlags flags = kAudioUnitRenderAction_OutputIsSilence;
        check(render(flags), "Warm interleaved render");
        heard |= !(flags & kAudioUnitRenderAction_OutputIsSilence) &&
            std::any_of(samples.begin(), samples.begin() + 2 * block, [](float x) { return x != 0; });
    }
    if (!heard) throw std::runtime_error("No wet signal before reset");
    const auto resetStatus = unit.reset();
    if (lateStatus || resetStatus)
        throw std::runtime_error("SetRenderCallback after Initialize = " + std::to_string(lateStatus) +
                                 ", Reset after Render = " + std::to_string(resetStatus));
    level = 0;
    for (unsigned i = 0; i < 8192; i += block) {
        AudioUnitRenderActionFlags flags = 0;
        check(render(flags), "Post-reset interleaved render");
        if (!(flags & kAudioUnitRenderAction_OutputIsSilence) ||
            std::any_of(samples.begin(), samples.begin() + 2 * block, [](float x) { return x != 0; }))
            throw std::runtime_error("Prior audio survived Reset");
    }
    check(connect({}), "Disconnect input");
    AudioUnitRenderActionFlags flags = 0;
    if (render(flags) != kAudioUnitErr_NoConnection) throw std::runtime_error("Missing input error was not returned");
    check(connect(source), "Reconnect input");
    check(render(flags), "Render after reconnect");
    check(unit.uninitialize(), "Lifecycle Uninitialize");
    const AudioStreamBasicDescription planar{48000, kAudioFormatLinearPCM,
        kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved, 4, 1, 4, 2, 32, 0};
    for (auto scope : {kAudioUnitScope_Input, kAudioUnitScope_Output})
        check(unit.setProperty(kAudioUnitProperty_StreamFormat, scope, &planar, sizeof(planar)), "Planar format");
}

AudioComponentFactoryFunction factoryFor(const char* path, bool installed) {
    if (installed) return nullptr;
    auto* bundle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!bundle) throw std::runtime_error(dlerror());
    auto factory = reinterpret_cast<AudioComponentFactoryFunction>(dlsym(bundle, "Lex480ProbeFactory"));
    if (!factory) throw std::runtime_error("Bundle factory missing");
    return factory;
}

AudioComponentDescription description(bool installed) {
    return {kAudioUnitType_Effect, installed ? code('L', '4', '8', 'P') : code('T', '4', '8', 'P'),
            code('L', 'o', 'c', '4'), kAudioComponentFlag_SandboxSafe, 0};
}

#include "au_larc_audit.hpp"
#include "au_factory_audit.hpp"
#include "au_dual_audit.hpp"

int exercise(const char* path, const char* input, const char* output, const char* timingPath, unsigned block,
             bool installed) {
    if (block == 0 || block > maxFrames) throw std::runtime_error("Unsupported smoke block size");
    ProbeInstance unit(factoryFor(path, installed), description(installed), installed);
    checkControls(unit);
    checkLifecycle(unit, block);
    Fixture fixture(input);
    AURenderCallbackStruct callback{pull, &fixture};
    check(unit.setProperty(kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input,
                           &callback, sizeof(callback)), "SetRenderCallback");
    const UInt32 maximum = block;
    check(unit.setProperty(kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global,
                           &maximum, sizeof(maximum)), "MaximumFramesPerSlice");
    Float64 latency = 0;
    UInt32 size = sizeof(latency);
    check(unit.getProperty(kAudioUnitProperty_Latency, &latency, &size), "Latency");
    if (std::abs(latency * 48000 - 1) > 1e-12) throw std::runtime_error("Fixture latency is not one sample");
    check(unit.initialize(), "AudioUnitInitialize");

    const unsigned total = fixture.frames() + 1;
    std::vector<std::int32_t> result(2 * total);
    struct Measurement { double wallMs, scheduledMs, threadMs, wakeMs; };
    std::vector<Measurement> timing((total + block - 1) / block);
#ifdef LEX480_PROFILE_BLOCKS
    BlockProfile profile(path, timingPath);
#endif
    std::array<float, 2 * maxFrames> planes;
    mach_timebase_info_data_t clock{};
    if (mach_timebase_info(&clock) != KERN_SUCCESS) throw std::runtime_error("mach_timebase_info failed");
    const auto ticks = [&](std::uint64_t ns) { return ns * clock.denom / clock.numer; };
    const auto ms = [&](std::uint64_t duration) { return duration * (clock.numer / double(clock.denom)) / 1e6; };
    const auto period = static_cast<std::uint32_t>(ticks(std::uint64_t{block} * 1'000'000'000 / 48000));
    thread_time_constraint_policy_data_t config{period, period * 2 / 3, period, TRUE};
    const auto thread = mach_thread_self();
    const auto policy = thread_policy_set(thread, THREAD_TIME_CONSTRAINT_POLICY,
        reinterpret_cast<thread_policy_t>(&config), THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    if (policy != KERN_SUCCESS) throw std::runtime_error("Fixture could not set its audio clock thread policy");
    const auto origin = mach_absolute_time() + ticks(2'000'000);
    unsigned nextEdit = 0;
    OSStatus status = noErr;
    for (unsigned frame = 0; frame < total; frame += block) {
        const unsigned frames = std::min(total - frame, block);
        std::array<AudioUnitParameterEvent, 64> events{};
        unsigned count = 0;
        while (nextEdit < fixture.edits.size() && fixture.edits[nextEdit].offset < frame + frames) {
            const auto& edit = fixture.edits[nextEdit++];
            if (count == events.size() || edit.offset < frame) {
                status = kAudioUnitErr_InvalidParameter;
                break;
            }
            auto& e = events[count++];
            e.scope = kAudioUnitScope_Global;
            e.eventType = kParameterEvent_Immediate;
            e.eventValues.immediate.bufferOffset = edit.offset - frame;
            switch (edit.parameter) {
            case 4: e.parameter = 0; e.eventValues.immediate.value = 2.0f * edit.value; break;
            case 6: e.parameter = 2; e.eventValues.immediate.value = (edit.value * 832u / 100u) / 100.0f; break;
            case UINT32_MAX: e.parameter = 1; e.eventValues.immediate.value = static_cast<float>(edit.value); break;
            default:
                if (edit.parameter < 0x10000) status = kAudioUnitErr_InvalidParameter;
                else {
                    e.parameter = edit.parameter - 0x10000;
                    e.eventValues.immediate.value = std::bit_cast<float>(edit.value);
                }
                break;
            }
        }
        if (status) break;
        AudioTimeStamp timestamp{};
        timestamp.mSampleTime = frame;
        timestamp.mFlags = kAudioTimeStampSampleTimeValid;
        AudioBuffers buffers{2, {{1, static_cast<UInt32>(frames * sizeof(float)), planes.data()},
                                  {1, static_cast<UInt32>(frames * sizeof(float)), planes.data() + maxFrames}}};
        const auto due = origin + ticks(std::uint64_t{frame} * 1'000'000'000 / 48000);
        while (mach_absolute_time() < due) mach_wait_until(due);
#ifdef LEX480_PROFILE_BLOCKS
        profile.frame.store(frame,std::memory_order_release);
#endif
        const auto began = mach_absolute_time();
        const auto cpuStart = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        unsigned immediate = 0;
        while (immediate < count && events[immediate].eventValues.immediate.bufferOffset == 0 && !status) {
            const auto& event = events[immediate++];
            status = unit.setParameter(event.parameter, event.eventValues.immediate.value);
        }
        if (!status && count > immediate) status = unit.schedule(events.data() + immediate, count - immediate);
        AudioUnitRenderActionFlags flags = 0;
        if (!status) status = unit.render(&flags, &timestamp, frames, buffers.list());
        const auto cpuEnd = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        const auto end = mach_absolute_time();
#ifdef LEX480_PROFILE_BLOCKS
        profile.frame.store(UINT32_MAX,std::memory_order_release);
#endif
        timing[frame / block] = {ms(end - began), ms(end - due), (cpuEnd - cpuStart) / 1e6, ms(began - due)};
        if (status) break;
        for (unsigned i = 0; i < frames; ++i) {
            result[2 * (frame + i)] = static_cast<std::int32_t>(std::lround(planes[i] * pcmScale));
            result[2 * (frame + i) + 1] = static_cast<std::int32_t>(std::lround(planes[i + maxFrames] * pcmScale));
        }
    }
    thread_standard_policy_data_t normal{};
    thread_policy_set(thread, THREAD_STANDARD_POLICY, reinterpret_cast<thread_policy_t>(&normal),
                      THREAD_STANDARD_POLICY_COUNT);
    mach_port_deallocate(mach_task_self(), thread);
    check(status, "AudioUnitScheduleParameters or AudioUnitRender");
    check(unit.uninitialize(), "AudioUnitUninitialize");
    std::ofstream file(output, std::ios::binary);
    if (!file.write(reinterpret_cast<const char*>(result.data()), result.size() * sizeof(result[0])))
        throw std::runtime_error("Could not write smoke PCM");
    std::ofstream stats(timingPath);
    stats << "frame,wall_ms,scheduled_ms,thread_cpu_ms,wake_ms\n";
    for (unsigned i = 0; i < timing.size(); ++i)
        stats << i * block << ',' << timing[i].wallMs << ',' << timing[i].scheduledMs << ','
              << timing[i].threadMs << ',' << timing[i].wakeMs << '\n';
    std::cout << unit.route() << '\n';
    std::cout << "AudioComponent v2 render passed, " << total << " frames\n";
    return 0;
}

// Render the initial prepared board, including its last delayed sample.
int renderPrepared(const char* binary, const char* input, const char* outputPath, unsigned block) {
    if (!block || block > maxFrames) throw std::runtime_error("Unsupported block size");
    ProbeInstance au(factoryFor(binary, false), description(false), false);
    Fixture fixture(input);
    if (!fixture.edits.empty()) throw std::runtime_error("Frequency check expects the factory setting");
    AURenderCallbackStruct callback{pull, &fixture};
    check(au.setProperty(kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input,
                         &callback, sizeof(callback)), "Connect input");
    UInt32 maximum = block;
    check(au.setProperty(kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global,
                         &maximum, sizeof(maximum)), "Set block size");
    Float64 sampleRate = 0;
    UInt32 bytes = sizeof(sampleRate);
    check(au.getProperty(kAudioUnitProperty_SampleRate, &sampleRate, &bytes), "Read sample rate");
    if (sampleRate != 48000) throw std::runtime_error("Frequency check requires 48 kHz");
    check(au.initialize(), "Initialize");
    Float64 latency = 0;
    bytes = sizeof(latency);
    check(au.getProperty(kAudioUnitProperty_Latency, &latency, &bytes), "Read latency");
    if (std::abs(latency * sampleRate - 1) > 1e-12)
        throw std::runtime_error("Frequency check expects one sample of latency");
    std::ofstream output(outputPath, std::ios::binary);
    if (!output) throw std::runtime_error("Could not open PCM output");
    std::array<float, 2 * maxFrames> planes{};
    std::array<std::int32_t, 2 * maxFrames> pcm{};
    const auto total = fixture.frames() + 1;
    for (unsigned frame = 0; frame < total; frame += block) {
        const auto count = std::min(block, total - frame);
        AudioBuffers buffers{2, {{1, count * UInt32{sizeof(float)}, planes.data()},
                                  {1, count * UInt32{sizeof(float)}, planes.data() + block}}};
        AudioTimeStamp timestamp{};
        timestamp.mSampleTime = frame;
        timestamp.mFlags = kAudioTimeStampSampleTimeValid;
        AudioUnitRenderActionFlags flags = 0;
        check(au.render(&flags, &timestamp, count, buffers.list()), "AudioUnitRender");
        for (unsigned n = 0; n < count; ++n) {
            if (!std::isfinite(planes[n]) || !std::isfinite(planes[n + block]))
                throw std::runtime_error("Non-finite PCM returned by the AU");
            pcm[2 * n] = std::lround(planes[n] * pcmScale);
            pcm[2 * n + 1] = std::lround(planes[n + block] * pcmScale);
        }
        const auto drop = frame == 0 ? 2 : 0;
        output.write(reinterpret_cast<const char*>(pcm.data() + drop), (2 * count - drop) * sizeof(pcm[0]));
    }
    if (!output) throw std::runtime_error("PCM write failed");
    std::cout << au.route() << '\n';
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 6 && std::string_view(argv[1]) == "--prepared-pcm")
            return renderPrepared(argv[2], argv[3], argv[4], static_cast<unsigned>(std::stoul(argv[5])));
        if (argc == 3 && std::string_view(argv[1]) == "--dual-machines") return auditDualMachines(argv[2]);
        if (argc == 3 && std::string(argv[1]) == "--factory-contract") return auditProgramMenu(argv[2], true);
        if (argc == 3 && std::string(argv[1]) == "--program-menu") return auditProgramMenu(argv[2]);
        if (argc == 4 || argc == 5) {
            const std::string_view mode(argv[1]);
            const bool omitSize = mode == "--non-size-clock";
            if (mode == "--program-clock" || mode == "--factory-clock" || mode == "--extended-clock" || mode == "--hall-clock" || omitSize) {
                const auto block = argc == 5 ? static_cast<unsigned>(std::stoi(argv[4])) : 256u;
                const auto plan = mode == "--program-clock" ? ClockPlan::Program
                    : mode == "--extended-clock" || omitSize ? ClockPlan::Extended
                    : mode == "--hall-clock" ? ClockPlan::Hall : ClockPlan::Factory;
                return clockFactory(argv[2], argv[3], plan, block, omitSize);
            }
        }
        if ((argc == 7 || argc == 8) && std::string_view(argv[1]) == "--factory-plan") {
            const auto block = argc == 8 ? static_cast<unsigned>(std::stoi(argv[7])) : 256u;
            return auditFactory(argv[2], argv[3], argv[4], argv[5], argv[6], block);
        }
        if (argc == 4 && std::string(argv[1]) == "--larc-audit") return auditLarc(argv[2], argv[3]);
        if (argc != 6 && (argc != 7 || std::string(argv[6]) != "--system")) return 2;
        return exercise(argv[1], argv[2], argv[3], argv[4], static_cast<unsigned>(std::stoul(argv[5])), argc == 7);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
