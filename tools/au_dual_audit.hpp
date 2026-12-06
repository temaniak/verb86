// Integration checks for the two output buses of the local Audio Unit.
struct DualFixture {
    std::vector<float> signal;
    unsigned pulls = 0;

    static OSStatus read(void* owner, AudioUnitRenderActionFlags*, const AudioTimeStamp* timestamp,
                         UInt32, UInt32 count, AudioBufferList* output) {
        auto& self = *static_cast<DualFixture*>(owner);
        ++self.pulls;
        const auto start = static_cast<unsigned>(timestamp->mSampleTime);
        for (unsigned c = 0; c < 2; ++c) {
            auto* plane = static_cast<float*>(output->mBuffers[c].mData);
            for (unsigned i = 0; i < count; ++i) plane[i] = self.signal[2*(start+i)+c];
        }
        return noErr;
    }
};

struct DualResult {
    std::vector<float> main, aux;
};

void requireDual(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void setRouting(ProbeInstance& unit, lex480::Routing route) {
    check(unit.setProperty(lex480::routingProperty, kAudioUnitScope_Global, &route, sizeof(route)), "Set routing");
}

int auditDualMachines(const char* binary) {
    using lex480::Configuration;
    using lex480::Monitor;
    constexpr unsigned block = 128, frames = 48000;
    auto factory = factoryFor(binary, false);
    const AudioComponentDescription desc{code('a','u','f','x'), code('V','b','8','6'), code('N','k','S','f'), 0, 0};
    std::vector<float> original(2 * frames);
    original[2*512] = .25f;
    original[2*2048+1] = -.1875f;
    original[2*18176] = -.25f;
    original[2*20096+1] = .1875f;

    const auto run = [&](lex480::Routing route, unsigned positionA, unsigned positionB, const std::vector<float>& input,
                         bool editA = false, bool twoBuses = true, bool recall = false, bool scheduled = false) {
        ProbeInstance unit(factory, desc, false);
        DualFixture fixture{input};
        AURenderCallbackStruct callback{DualFixture::read, &fixture};
        check(unit.setProperty(kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, &callback, sizeof(callback)),
              "Set dual input");
        const UInt32 count = twoBuses ? 2 : 1;
        check(unit.setProperty(kAudioUnitProperty_ElementCount, kAudioUnitScope_Output, &count, sizeof(count)),
              "Set output bus count");
        if (lex480::dual(route.mode)) {
            route.focus = 1;
            setRouting(unit, route);
            check(unit.setParameter(1, positionB), "Load Machine B");
        }
        route.focus = 0;
        setRouting(unit, route);
        check(unit.setParameter(1, positionA), "Load Machine A");
        if (editA) check(unit.setParameter(2, 50.0f), "Edit A Delay 1 L");

        if (recall) {
            CFDictionaryRef saved = nullptr;
            UInt32 size = sizeof(saved);
            check(unit.getProperty(kAudioUnitProperty_ClassInfo, &saved, &size), "Save both machines");
            check(unit.setParameter(1, 0), "Change A before recall");
            route.focus = 1;
            setRouting(unit, route);
            check(unit.setParameter(1, 1), "Change B before recall");
            const auto status = unit.setProperty(kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, &saved, sizeof(saved));
            CFRelease(saved);
            check(status, "Restore both machines");
            size = sizeof(route);
            check(unit.getProperty(lex480::routingProperty, &route, &size), "Read restored routing");
            requireDual(route.focus == 0 && route.mode == Configuration::StereoSplit, "Restore lost configuration or edit focus");
        }

        check(unit.initialize(), "Initialize two machines");
        lex480::EditorState state{};
        UInt32 size = sizeof(state);
        check(unit.getProperty(lex480::editorStateProperty, &state, &size), "Read Machine A");
        requireDual(state.romReady, "Dual test requires the imported V4.10 ROM");
        requireDual(state.machine == 0 && state.preset == (positionA == 0 ? 1 : 52), "A program selection differs");
        if (editA) {
            float delay = 0;
            check(unit.getParameter(2, &delay), "Read back A Delay 1 L");
            if (std::abs(delay - 50.0f) > .1f)
                throw std::runtime_error("Saved Delay 1 L did not round-trip: " + std::to_string(delay));
        }
        Float64 latency = 0;
        size = sizeof(latency);
        check(unit.getProperty(kAudioUnitProperty_Latency, &latency, &size), "Read declared latency");
        requireDual(std::abs(latency * 48000 - lex480::latency(route.mode)) < 1e-12, "Wrong declared latency");

        DualResult out{std::vector<float>(input.size()), std::vector<float>(input.size())};
        std::array<float, block> left, right;
        const auto pullBus = [&](unsigned bus, unsigned frame, auto& dest) {
            AudioBuffers buffers{2, {{1, sizeof(left), left.data()}, {1, sizeof(right), right.data()}}};
            AudioUnitRenderActionFlags flags = 0;
            AudioTimeStamp time{};
            time.mSampleTime = frame;
            time.mFlags = kAudioTimeStampSampleTimeValid;
            check(unit.render(&flags, &time, block, buffers.list(), bus), "Render output bus");
            for (unsigned i = 0; i < block; ++i) {
                dest[2*(frame+i)] = left[i];
                dest[2*(frame+i)+1] = right[i];
            }
        };
        for (unsigned frame = 0; frame < frames; frame += block) {
            const bool auxFirst = twoBuses && ((frame / block) % 2);
            if (lex480::dual(route.mode) && frame == 16384) {
                if (scheduled) {
                    AudioUnitParameterEvent edit{};
                    edit.scope = kAudioUnitScope_Global;
                    edit.parameter = 2;
                    edit.eventType = kParameterEvent_Immediate;
                    edit.eventValues.immediate = {37, 50.0f};
                    check(unit.schedule(&edit, 1), "Schedule A Delay 1 L at offset 37");
                }
                route.focus = 1;
                setRouting(unit, route);
                size = sizeof(state);
                check(unit.getProperty(lex480::editorStateProperty, &state, &size), "Read Machine B");
                requireDual(state.machine == 1 && state.preset == (positionB == 0 ? 1 : 52),
                            "MACH did not select Machine B");
            }
            if (auxFirst) pullBus(1, frame, out.aux);
            pullBus(0, frame, out.main);
            if (twoBuses && !auxFirst) pullBus(1, frame, out.aux);
        }
        requireDual(fixture.pulls == frames / block, "Input was pulled more than once for the same AU slice");
        return out;
    };

    const auto delay = run({Configuration::Single}, 1, 0, original);
    const auto hall = run({Configuration::Single}, 0, 0, original);
    requireDual(delay.main == delay.aux && hall.main == hall.aux, "Single did not mirror Main to Aux");
    const auto split = run({Configuration::StereoSplit}, 1, 0, original);
    requireDual(split.main == delay.main && split.aux == hall.main, "Stereo Split differs from the independent references");
    const auto edited = run({Configuration::StereoSplit}, 1, 0, original, true, true, true);
    requireDual(edited.aux == split.aux, "Editing and recalling A changed the output of B");
    requireDual(edited.main != split.main, "Editing and recalling A did not change Delay 1 L audio");
    const auto late = run({Configuration::StereoSplit}, 1, 0, original, false, true, false, true);
    requireDual(late.aux == split.aux && late.main != split.main, "MACH redirected an already-scheduled edit");
    const auto same = run({Configuration::StereoSplit}, 1, 1, original, true);
    requireDual(same.main == edited.main && same.aux == delay.main, "Two instances of Double Delay share fader state");

    auto onlyL = original, onlyR = original;
    for (unsigned i = 0; i < frames; ++i) {
        onlyL[2*i+1] = onlyL[2*i];
        onlyR[2*i] = onlyR[2*i+1];
    }
    const auto mono = run({Configuration::MonoSplit}, 1, 0, original);
    requireDual(mono.main == run({Configuration::Single}, 1, 0, onlyL).main &&
                mono.aux == run({Configuration::Single}, 0, 0, onlyR).main, "Mono Split connected the wrong inputs");

    auto aligned = delay.main;
    std::move_backward(aligned.begin(), aligned.end()-2, aligned.end());
    aligned[0] = aligned[1] = 0;
    const auto cascade = run({Configuration::Cascade}, 1, 0, original);
    requireDual(cascade.main == run({Configuration::Single}, 0, 0, delay.main).main && cascade.aux == aligned,
                "Cascade differs from a digital A to B connection with aligned Aux");
    const auto mix = run({Configuration::StereoSplit, Monitor::Mix}, 1, 0, original, false, false);
    for (unsigned i = 0; i < mix.main.size(); ++i)
        requireDual(mix.main[i] == .5f * (split.main[i] + split.aux[i]), "Stereo monitor mix differs");
    std::cout << "Dual AU passed: Main/Aux, MACH, independent edits and recall, all configurations, stereo monitor." << std::endl;
    return 0;
}
