// Standalone internal AU host. Compile only with the private Size scale.
// The v2 factory and selectors below use the same source as the local AU.
#include "../native/au_probe.cpp"
#include <chrono>
#include <iostream>
#include <memory>

namespace {
constexpr unsigned block = 256, editFrame = 8192, freshStrike = 12288;
constexpr std::array<unsigned,3> edits{8192,32768,57344}, hits{16384,40960,65536}, sizeWords{31,0,30};
constexpr AudioUnitParameterID sizeID = larc::controls.size()-1;
static_assert(larc::controls[sizeID].board == 0 && larc::controls[sizeID].index == 0 &&
              larc::controls[sizeID].factory == 30);

#ifdef LEX480_EXTERNAL_UNIT
// The witness inspects the active board after each render. Load every
// diagnostic selector from the same Mach-O as the Audio Unit factory.
decltype(&Lex480ProbeFactory) testedFactory;
decltype(&lex480_controller_state) testedState;
decltype(&lex480_controller_events) testedEvents;
decltype(&lex480_controller_error) testedError;
#else
constexpr auto testedFactory = Lex480ProbeFactory;
constexpr auto testedState = lex480_controller_state;
constexpr auto testedEvents = lex480_controller_events;
constexpr auto testedError = lex480_controller_error;
#endif

struct Strikes {
    bool fresh = false;
    unsigned freshFrame = freshStrike;
    unsigned freshDelivered = 0;
    bool cycle = false;
    unsigned mask = 0;
    bool noise = false, silence = false;
    std::uint32_t random = 71;
};

OSStatus strikes(void* context, AudioUnitRenderActionFlags*, const AudioTimeStamp* when,
                 UInt32, UInt32 count, AudioBufferList* data) {
    auto& input = *static_cast<Strikes*>(context);
    if (data->mNumberBuffers != 2) return kAudioUnitErr_FormatNotSupported;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned frame = static_cast<unsigned>(when->mSampleTime) + i;
        bool post = frame == input.freshFrame && input.fresh;
        if (input.cycle) {
            post = false;
            for (unsigned j = 0; j < hits.size(); ++j)
                post |= frame == hits[j] && (input.mask & (1u << j));
        }
        if (post) ++input.freshDelivered;
        const bool hit = frame == 0 || frame == 4096 || post;
        for (unsigned ch = 0; ch < 2; ++ch) {
            float sample = hit && !input.silence ? (ch ? 0.25f : 0.5f) : 0;
            if (input.noise) {
                input.random = 1664525u*input.random+1013904223u;
                sample = (static_cast<int>(input.random >> 16)-32768) / 131072.0f;
            }
            static_cast<float*>(data->mBuffers[ch].mData)[i] = sample;
        }
    }
    return noErr;
}

template<auto Method, typename... Args>
OSStatus invoke(AudioComponentPlugInInterface* au, SInt16 selector, Args... args) {
    auto proc = reinterpret_cast<decltype(Method)>(au->Lookup(selector));
    return proc ? proc(au, args...) : kAudioUnitErr_InvalidProperty;
}

int exercise(bool change, Strikes input, const char* pcmPath, unsigned total, bool effects = false) {
    const unsigned post = input.freshFrame;
    if (post <= editFrame || post >= total || total % block || total > 96000) return 1;
    AudioComponentDescription description{kAudioUnitType_Effect, 0, 0, 0, 0};
    auto* au = testedFactory(&description);
    if (!au || au->Open(au, reinterpret_cast<AudioComponentInstance>(au)) != noErr) return 2;
    std::unique_ptr<AudioComponentPlugInInterface, decltype(au->Close)> lifetime(au, au->Close);
    AURenderCallbackStruct pull{strikes, &input};
    AudioUnitParameterValue word = 0;
    Float64 rate = 0;
    UInt32 rateBytes = sizeof(rate);
    if (invoke<&setProperty>(au, kAudioUnitSetPropertySelect, kAudioUnitProperty_SetRenderCallback,
                             kAudioUnitScope_Input, 0, &pull, sizeof(pull)) ||
        invoke<&setProperty>(au, kAudioUnitSetPropertySelect, kAudioUnitProperty_MaximumFramesPerSlice,
                             kAudioUnitScope_Global, 0, &block, sizeof(block)) ||
        invoke<&initialize>(au, kAudioUnitInitializeSelect) ||
        invoke<&getProperty>(au, kAudioUnitGetPropertySelect, kAudioUnitProperty_SampleRate,
                             kAudioUnitScope_Output, 0, &rate, &rateBytes) || rate != 48000 ||
        invoke<&getParameter>(au, kAudioUnitGetParameterSelect, sizeID, kAudioUnitScope_Global, 0, &word) ||
        word != 30) return 3;
    std::ofstream pcmFile(pcmPath, std::ios::binary);
    std::ofstream events, contexts;
    if (input.cycle) {
        events.open(std::string(pcmPath)+".events", std::ios::binary);
        contexts.open(std::string(pcmPath)+".contexts", std::ios::binary);
        if (!events || !contexts) return 5;
    }
    std::array<float, block> left{}, right{};
    AudioBuffers output{2, {{1, block*sizeof(float), left.data()}, {1, block*sizeof(float), right.data()}}};
    auto* board = reinterpret_cast<Unit*>(au)->boards[0].engine;
    std::cout << "frame\tstatus\tpeak_l\tpeak_r\thost_pc\tnew_strikes_pulled\tfault";
    if (input.cycle) std::cout << "\trender_ns\tsize_word\tdco_word\tsize_scale";
    std::cout << '\n';
    for (unsigned frame = 0; frame < total; frame += block) {
        if (effects && frame == 0 && invoke<&setParameter>(au,kAudioUnitSetParameterSelect,larc::dco,
                                                          kAudioUnitScope_Global,0,10.0f,0)) return 4;
        const auto edit = std::find(edits.begin(),edits.end(),frame);
        if (change && (input.cycle ? edit != edits.end() : frame == editFrame)) {
            const unsigned target = input.cycle ? sizeWords[edit-edits.begin()] : 31;
            if (invoke<&setParameter>(au, kAudioUnitSetParameterSelect, sizeID, kAudioUnitScope_Global,
                                      0, static_cast<float>(target), 0) ||
                invoke<&getParameter>(au, kAudioUnitGetParameterSelect, sizeID, kAudioUnitScope_Global,
                                      0, &word) || word != target) return 4;
        }
        AudioTimeStamp when{};
        when.mSampleTime = frame;
        when.mFlags = kAudioTimeStampSampleTimeValid;
        AudioUnitRenderActionFlags flags = 0;
        const auto start = std::chrono::steady_clock::now();
        const auto status = invoke<&render>(au, kAudioUnitRenderSelect, &flags, &when, 0, block, output.list());
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now()-start).count();
        std::array<std::int32_t, 2*block> samples;
        std::array<int, 2> peaks{};
        if (status == noErr) {
            for (unsigned i = 0; i < block; ++i) {
                samples[2*i] = std::lround(left[i]*pcmScale);
                samples[2*i+1] = std::lround(right[i]*pcmScale);
                for (unsigned ch = 0; ch < 2; ++ch) peaks[ch] = std::max(peaks[ch], std::abs(samples[2*i+ch]));
            }
            pcmFile.write(reinterpret_cast<const char*>(samples.data()), sizeof(samples));
        }
        Lex480CpuState state{};
        testedState(board, -1, &state);
        std::cout << frame << '\t' << status << '\t';
        if (status == noErr) std::cout << peaks[0] << '\t' << peaks[1];
        else std::cout << '\t';
        std::cout << '\t' << std::hex << state.pc << std::dec << '\t' << input.freshDelivered << '\t';
        if (status) std::cout << testedError(board);
        if (input.cycle) {
            unsigned count = 0;
            const auto* trace = testedEvents(board,&count);
            for (unsigned i = 0; i < count; ++i) {
                const auto kind = trace[i].kind;
                if (kind == 0 || kind == 9 || kind == 10 || kind == 11 || kind == 14 ||
                    kind == 17 || kind == 20 || kind == 23 || kind == 27)
                    events.write(reinterpret_cast<const char*>(trace+i),sizeof(*trace));
            }
            const auto readWord = [&](unsigned addr) { return 256*state.ram[addr]+state.ram[addr+1]; };
            std::cout << '\t' << elapsed << '\t' << readWord(0xbba2) << '\t' << readWord(0xbba2+46)
                      << '\t' << readWord(0xbb58);
            if (frame+block == editFrame || std::find(hits.begin(),hits.end(),frame) != hits.end()) {
                // RAM only, for the original display routines. Capture after the timed callback.
                contexts.write(reinterpret_cast<const char*>(state.ram+0xb000),0x1400);
            }
        }
        std::cout << '\n';
        if (status && (input.cycle || frame >= post)) break;
    }
    return pcmFile && invoke<&uninitialize>(au, kAudioUnitUninitializeSelect) == noErr ? 0 : 5;
}
}

int main(int argc, char** argv) {
#ifdef LEX480_EXTERNAL_UNIT
    if (argc < 2) return 1;
    auto* image = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!image) { std::cerr << dlerror() << '\n'; return 1; }
    testedFactory = reinterpret_cast<decltype(testedFactory)>(dlsym(image, "Lex480ProbeFactory"));
    testedState = reinterpret_cast<decltype(testedState)>(dlsym(image, "lex480_controller_state"));
    testedEvents = reinterpret_cast<decltype(testedEvents)>(dlsym(image, "lex480_controller_events"));
    testedError = reinterpret_cast<decltype(testedError)>(dlsym(image, "lex480_controller_error"));
    if (!testedFactory || !testedState || !testedEvents || !testedError) return 1;
    --argc;
    ++argv;
#endif
    if (argc != 4 && argc != 6) return 1;
    const std::string_view mode = argv[1], signal = argv[2];
    if (mode == "cycle" || mode == "cycle-effects") {
        Strikes input;
        input.cycle = true;
        input.noise = signal == "noise";
        input.silence = signal == "silence";
        if (!input.noise && !input.silence) input.mask = std::stoul(argv[2]);
        if (input.mask > 7) return 1;
        return exercise(true,input,argv[3],90112,mode == "cycle-effects");
    }
    return exercise(mode == "edit",{signal == "strike", argc == 6 ? static_cast<unsigned>(std::stoul(argv[4])) : freshStrike},
                    argv[3], argc == 6 ? std::stoul(argv[5]) : 16384);
}
