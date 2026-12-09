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
    constexpr unsigned block = 128, frames = 48000, mixID = 247;
    auto factory = factoryFor(binary, false);
    const AudioComponentDescription desc{code('a','u','f','x'), code('V','b','8','6'), code('N','k','S','f'), 0, 0};
    std::vector<float> original(2 * frames);
    original[2*512] = .2512345f;
    original[2*2048+1] = -.1876543f;
    original[2*18176] = -.25f;
    original[2*20096+1] = .1875f;

    const auto run = [&](lex480::Routing route, unsigned positionA, unsigned positionB, const std::vector<float>& input,
                         bool editA = false, bool twoBuses = true, bool recall = false, bool scheduled = false,
                         unsigned wet = 100, bool previousState = false, bool killDry = false) {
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
        check(unit.setParameter(mixID, wet), "Set Global Dry/Wet");
        const UInt32 kill = killDry;
        check(unit.setProperty(lex480::killDryProperty, kAudioUnitScope_Global, &kill, sizeof(kill)), "Set Kill Dry");

        if (recall) {
            const auto savedRoute = route;
            CFDictionaryRef saved = nullptr;
            UInt32 size = sizeof(saved);
            check(unit.getProperty(kAudioUnitProperty_ClassInfo, &saved, &size), "Save both machines");
            if (previousState) {
                const auto data = static_cast<CFDataRef>(CFDictionaryGetValue(saved, CFSTR(kAUPresetDataKey)));
                requireDual(data, "Missing session payload");
                const auto payload = verb86V2Fixture({CFDataGetBytePtr(data),
                    static_cast<std::size_t>(CFDataGetLength(data))});
                requireDual(!payload.empty(), "Unexpected session layout");
                const auto old = CFDataCreate(nullptr, payload.data(), static_cast<CFIndex>(payload.size()));
                auto copy = CFDictionaryCreateMutableCopy(nullptr, 0, saved);
                CFDictionarySetValue(copy, CFSTR(kAUPresetDataKey), old);
                CFRelease(old);
                CFRelease(saved);
                saved = copy;
            }
            check(unit.setParameter(mixID, 81), "Change Dry/Wet before recall");
            const UInt32 unkill = !kill;
            check(unit.setProperty(lex480::killDryProperty, kAudioUnitScope_Global, &unkill, sizeof(unkill)),
                  "Change Kill Dry before recall");
            check(unit.setParameter(1, 0), "Change A before recall");
            route.focus = 1;
            setRouting(unit, route);
            check(unit.setParameter(1, 1), "Change B before recall");
            const auto status = unit.setProperty(kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, &saved, sizeof(saved));
            CFRelease(saved);
            check(status, "Restore both machines");
            size = sizeof(route);
            check(unit.getProperty(lex480::routingProperty, &route, &size), "Read restored routing");
            requireDual(route.focus == savedRoute.focus && route.mode == savedRoute.mode,
                        "Restore lost configuration or edit focus");
        }

        check(unit.initialize(), "Initialize two machines");
        lex480::EditorState state{};
        UInt32 size = sizeof(state);
        check(unit.getProperty(lex480::editorStateProperty, &state, &size), "Read Machine A");
        requireDual(state.romReady, "Dual test requires the imported V4.10 ROM");
        requireDual(state.wetMix == (previousState ? 100u : wet), "Global Dry/Wet did not round-trip");
        requireDual(state.killDry == kill, "Global Kill Dry did not round-trip");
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
                requireDual(state.killDry == kill, "MACH changed Global Kill Dry");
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
    auto alignedHall = hall.main;
    std::move_backward(alignedHall.begin(), alignedHall.end()-2, alignedHall.end());
    alignedHall[0] = alignedHall[1] = 0;
    const auto reverse = run({Configuration::Cascade}, 0, 1, original);
    const auto reverseRef = run({Configuration::Single}, 1, 0, hall.main);
    requireDual(reverse.main == reverseRef.main && reverse.aux == alignedHall &&
                std::any_of(reverse.main.begin(), reverse.main.end(), [](float v) { return v != 0; }),
                "Hall into Double Delay did not produce the chained signal");
    const auto realReverse = run({Configuration::CascadeReverse}, 1, 0, original);
    requireDual(realReverse.main == reverse.main && realReverse.aux == reverse.aux,
                "B to A differs from A to B with the independent programs swapped");
    requireDual(cascade.main != reverse.main && cascade.main != aligned && cascade.main != hall.main &&
                std::any_of(cascade.main.begin(), cascade.main.end(), [](float v) { return v != 0; }),
                "Cascade returned a single processor or silence");
    const auto mainMonitor = run({Configuration::Cascade, Monitor::Main}, 1, 0, original, false, false);
    const auto auxMonitor = run({Configuration::Cascade, Monitor::Aux}, 1, 0, original, false, false);
    requireDual(mainMonitor.main == cascade.main && auxMonitor.main == cascade.aux,
                "Stereo monitoring picked the wrong point in the cascade");

    auto dry = original;
    std::move_backward(dry.begin(), dry.end()-4, dry.end());
    std::fill_n(dry.begin(), 4, 0.0f);
    const auto dryOut = run({Configuration::Cascade}, 1, 0, original, false, true, true, false, 0);
    requireDual(dryOut.main == dry && dryOut.aux == dry, "Global 0% lost input precision or used the wrong latency");
    const auto blend = run({Configuration::Cascade}, 1, 0, original, false, true, true, false, 50);
    for (unsigned i = 0; i < dry.size(); ++i)
        requireDual(blend.main[i] == .5f * (dry[i] + cascade.main[i]) &&
                    blend.aux[i] == .5f * (dry[i] + cascade.aux[i]), "Global mix entered the cascade or changed a DSP gain");
    const auto killed = run({Configuration::Cascade}, 1, 0, original, false, true, true, false, 50, false, true);
    for (unsigned i = 0; i < dry.size(); ++i)
        requireDual(killed.main[i] == .5f * cascade.main[i] && killed.aux[i] == .5f * cascade.aux[i],
                    "Kill Dry changed the engine output or preserved external dry");
    const auto killedWet = run({Configuration::Cascade}, 1, 0, original, false, true, false, false, 100, false, true);
    requireDual(killedWet.main == cascade.main && killedWet.aux == cascade.aux,
                "Kill Dry entered an algorithm at 100% Wet");
    const auto killedDry = run({Configuration::Cascade}, 1, 0, original, false, true, false, false, 0, false, true);
    requireDual(std::all_of(killedDry.main.begin(), killedDry.main.end(), [](float v) { return v == 0; }) &&
                std::all_of(killedDry.aux.begin(), killedDry.aux.end(), [](float v) { return v == 0; }),
                "Kill Dry must mute both buses at 0% Wet");
    const auto old = run({Configuration::Cascade}, 1, 0, original, false, true, true, false, 50, true);
    requireDual(old.main == cascade.main && old.aux == cascade.aux, "Older session did not restore full Wet");

    const auto mix = run({Configuration::StereoSplit, Monitor::Mix}, 1, 0, original, false, false);
    for (unsigned i = 0; i < mix.main.size(); ++i)
        requireDual(mix.main[i] == .5f * (split.main[i] + split.aux[i]), "Stereo monitor mix differs");
    std::cout << "Dual AU passed: both cascade orders, Main/Aux, independent edits, global Dry/Wet, current and previous recall." << std::endl;
    return 0;
}
