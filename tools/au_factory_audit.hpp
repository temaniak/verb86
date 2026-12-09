// Offline host. Preset property calls finish before the corresponding audio
// boundary. Timing CSV covers only AudioUnitRender on this path.
int auditFactory(const char* binary, const char* input, const char* planPath,
                 const char* output, const char* timingPath, UInt32 block = 256) {
    if (!block || block > maxFrames) throw std::runtime_error("Unsupported factory fixture block size");
    ProbeInstance unit(factoryFor(binary, false), description(false), false);
    Fixture fixture(input);
    AURenderCallbackStruct callback{pull, &fixture};
    check(unit.setProperty(kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, &callback, sizeof(callback)), "Pull");
    check(unit.setProperty(kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, &block, sizeof(block)), "Block");
    CFArrayRef catalog = nullptr;
    UInt32 bytes = sizeof(catalog);
    check(unit.getProperty(kAudioUnitProperty_FactoryPresets, &catalog, &bytes), "FactoryPresets");
    for (CFIndex i = 0; i < CFArrayGetCount(catalog); ++i) {
        const auto* preset = static_cast<const AUPreset*>(CFArrayGetValueAtIndex(catalog, i));
        char name[96];
        if (!CFStringGetCString(preset->presetName, name, sizeof(name), kCFStringEncodingUTF8))
            throw std::runtime_error("Invalid factory name");
        std::cout << preset->presetNumber << '\t' << name << '\n';
    }
    CFRelease(catalog);
    const AUPreset invalid{-40, nullptr};
    if (unit.setProperty(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, &invalid, sizeof(invalid)) != kAudioUnitErr_InvalidPropertyValue)
        throw std::runtime_error("Unknown preset accepted");
    std::atomic<unsigned> notifications{0};
    unsigned recalls = 0, priorNotifications = 0;
    const auto listener = [](void* context, AudioUnit, AudioUnitPropertyID property, AudioUnitScope scope, AudioUnitElement) {
        if (property == kAudioUnitProperty_ParameterList && scope == kAudioUnitScope_Global)
            ++*static_cast<std::atomic<unsigned>*>(context);
    };
    check(unit.addObserver(kAudioUnitProperty_ParameterList, listener, &notifications), "Add preset observer");
    std::ifstream plan(planPath);
    if (!plan) throw std::runtime_error("Missing factory plan");
    std::ofstream out(output, std::ios::binary), timings(timingPath);
    timings << "frame,wall_ms\n";
    std::array<float, 2 * maxFrames> planes{};
    std::array<std::int32_t, 2 * maxFrames> pcm{};
    std::string line;
    bool have = bool(std::getline(plan, line)), initialized = false;
    for (unsigned frame = 0; frame < fixture.frames(); frame += block) {
        while (have) {
            std::istringstream cmd(line);
            unsigned at, id;
            std::string op;
            if (!(cmd >> at >> op >> id) || at < frame || at % block) throw std::runtime_error("Bad plan " + line);
            if (at != frame) break;
            if (op == "preset") {
                AUPreset preset{static_cast<SInt32>(id), nullptr};
                check(unit.setProperty(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, &preset, sizeof(preset)), "Recall");
                ++recalls;
            } else if (op == "program") {
                check(unit.setParameter(1, id), "Program selector");
                float actual = -1;
                check(unit.getParameter(1, &actual), "Program readback");
                if (actual != id) throw std::runtime_error("Wrong Program value " + line);
            } else if (op == "kill-dry") {
                const UInt32 enabled = id;
                check(unit.setProperty(lex480::killDryProperty, kAudioUnitScope_Global, &enabled, sizeof(enabled)), "Kill Dry");
            } else if (op == "pitch-sync" || op == "doppler-play") {
                const UInt32 pressed = id;
                check(unit.setProperty(lex480::larcActionProperty, kAudioUnitScope_Global, &pressed, sizeof(pressed)), "LARC action");
            } else if (op == "rom-import") {
                std::string source;
                std::getline(cmd >> std::ws, source);
                const auto path = CFStringCreateWithCString(nullptr, source.c_str(), kCFStringEncodingUTF8);
                if (!path) throw std::runtime_error("Invalid ROM path " + source);
                const auto result = unit.setProperty(lex480::romSourceProperty, kAudioUnitScope_Global, &path, sizeof(path));
                CFRelease(path);
                check(result, "Import ROM");
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
                lex480::EditorState state{};
                do {
                    bytes = sizeof(state);
                    check(unit.getProperty(lex480::editorStateProperty, &state, &bytes), "ROM import status");
                    if (state.romStatus != 1) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                } while (std::chrono::steady_clock::now() < deadline);
                if (state.romStatus != id) throw std::runtime_error("ROM import status " + std::to_string(state.romStatus) +
                                                                   ", expected " + std::to_string(id));
            } else if (op == "rom-read") {
                lex480::EditorState state{};
                bytes = sizeof(state);
                check(unit.getProperty(lex480::editorStateProperty, &state, &bytes), "ROM state");
                unsigned active = 0;
                if (!(cmd >> active) || state.romStatus != id || state.romReady != active)
                    throw std::runtime_error("Unexpected ROM state " + std::to_string(state.romStatus) +
                                             "/" + std::to_string(state.romReady) + " in " + line);
            } else if (op == "reject-preset") {
                std::string label;
                if (!std::getline(cmd >> std::ws, label)) throw std::runtime_error("Missing factory name");
                AUPreset preset{static_cast<SInt32>(id), nullptr};
                if (unit.setProperty(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, &preset, sizeof(preset))
                    != kAudioUnitErr_InvalidPropertyValue) throw std::runtime_error("Closed factory number accepted");
                const auto name = CFStringCreateWithCString(nullptr, label.c_str(), kCFStringEncodingUTF8);
                AudioUnitParameterValueFromString request{1, name, 0};
                bytes = sizeof(request);
                const auto result = unit.getProperty(kAudioUnitProperty_ParameterValueFromString, &request, &bytes);
                CFRelease(name);
                if (result != kAudioUnitErr_InvalidParameterValue) throw std::runtime_error("Closed factory name accepted");
            } else if (op == "schedule-program") {
                unsigned offset;
                if (!(cmd >> offset)) throw std::runtime_error("Missing sample offset");
                priorNotifications = notifications.load();
                AudioUnitParameterEvent event{};
                event.scope = kAudioUnitScope_Global;
                event.parameter = 1;
                event.eventType = kParameterEvent_Immediate;
                event.eventValues.immediate = {offset, static_cast<float>(id)};
                check(unit.schedule(&event, 1), "Schedule Program");
            } else if (op == "schedule-edit") {
                unsigned offset;
                float value;
                if (!(cmd >> offset >> value)) throw std::runtime_error("Missing scheduled edit");
                AudioUnitParameterEvent event{};
                event.scope = kAudioUnitScope_Global;
                event.parameter = id;
                event.eventType = kParameterEvent_Immediate;
                event.eventValues.immediate = {offset, value};
                check(unit.schedule(&event, 1), "Schedule fader");
            } else if (op == "wait-ready") {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                while (notifications.load() == priorNotifications && std::chrono::steady_clock::now() < deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                if (notifications.load() == priorNotifications) throw std::runtime_error("Preset preparation timed out");
            } else if (op == "present") {
                AUPreset preset{};
                bytes = sizeof(preset);
                check(unit.getProperty(kAudioUnitProperty_PresentPreset, &preset, &bytes), "PresentPreset");
                if (preset.presetName) CFRelease(preset.presetName);
                if (preset.presetNumber != static_cast<SInt32>(id)) throw std::runtime_error("Wrong preset " + line);
            } else if (op == "count") {
                std::vector<AudioUnitParameterID> list(id);
                bytes = list.size() * sizeof(AudioUnitParameterID);
                check(unit.getProperty(kAudioUnitProperty_ParameterList, list.data(), &bytes), "Visible parameters");
                if (bytes != id * sizeof(AudioUnitParameterID)) throw std::runtime_error("Wrong fader count " + line);
            } else if (op == "label") {
                std::string expected;
                std::getline(cmd >> std::ws, expected);
                const auto actual = parameterText(unit, id, nullptr);
                if (actual != expected) throw std::runtime_error("Wrong LARC display " + line + " read " + actual);
                float current;
                check(unit.getParameter(id, &current), "LARC readback");
                if (valueFromText(unit, id, actual) != current)
                    throw std::runtime_error("Wrong LARC value for label " + line);
            } else if (op == "parse") {
                float expected;
                std::string label;
                if (!(cmd >> expected) || !std::getline(cmd >> std::ws, label) || valueFromText(unit, id, label) != expected)
                    throw std::runtime_error("Wrong LARC value for " + line);
            } else if (op == "hidden") {
                float actual;
                if (unit.getParameter(id, &actual) != kAudioUnitErr_InvalidParameter ||
                    unit.setParameter(id, 1) != kAudioUnitErr_InvalidParameter)
                    throw std::runtime_error("Inactive fader accepted " + line);
            } else if (op == "tail-at-least") {
                Float64 seconds = 0;
                bytes = sizeof(seconds);
                check(unit.getProperty(kAudioUnitProperty_TailTime, &seconds, &bytes), "TailTime");
                if (seconds < id) throw std::runtime_error("Short tail hint " + line);
            } else if (op == "init") {
                check(unit.initialize(), "Initialize");
                initialized = true;
            } else if (op == "reinit") {
                check(unit.uninitialize(), "Uninitialize");
                check(unit.initialize(), "Reinitialize");
            } else {
                float value, actual;
                if (!(cmd >> value)) throw std::runtime_error("Missing value " + line);
                if (op == "set") check(unit.setParameter(id, value), "Edit");
                else if (op == "get") {
                    check(unit.getParameter(id, &actual), "Read");
                    if (std::abs(actual - value) > 0.0001f) throw std::runtime_error("Wrong readback " + line);
                } else throw std::runtime_error("Unknown plan " + line);
            }
            have = bool(std::getline(plan, line));
        }
        if (!initialized) { check(unit.initialize(), "Initialize"); initialized = true; }
        const unsigned n = std::min<unsigned>(block, fixture.frames() - frame);
        AudioBuffers buffers{2, {{1, n * UInt32(sizeof(float)), planes.data()},
                                  {1, n * UInt32(sizeof(float)), planes.data() + block}}};
        AudioTimeStamp ts{};
        ts.mFlags = kAudioTimeStampSampleTimeValid;
        ts.mSampleTime = frame;
        AudioUnitRenderActionFlags flags = 0;
        const auto start = mach_absolute_time();
        const auto status = unit.render(&flags, &ts, n, buffers.list());
        const auto elapsed = mach_absolute_time() - start;
        if (status) throw std::runtime_error("Render at frame " + std::to_string(frame) + " returned " + std::to_string(status));
        mach_timebase_info_data_t clock{};
        mach_timebase_info(&clock);
        timings << frame << ',' << elapsed * (clock.numer / double(clock.denom)) / 1e6 << '\n';
        for (unsigned i = 0; i < n; ++i) {
            pcm[2*i] = std::lround(planes[i] * pcmScale);
            pcm[2*i+1] = std::lround(planes[i+block] * pcmScale);
        }
        if (!out.write(reinterpret_cast<const char*>(pcm.data()), n * 2 * sizeof(pcm[0])))
            throw std::runtime_error("Factory PCM write failed");
    }
    if (have) throw std::runtime_error("Unconsumed command " + line);
    check(unit.removeObserver(kAudioUnitProperty_ParameterList, listener, &notifications), "Remove preset observer");
    if (notifications.load() < recalls) throw std::runtime_error("Missing factory menu change");
    std::cout << unit.route() << '\n';
    return 0;
}

void printFactoryParameters(ProbeInstance& unit, unsigned position) {
    std::array<AudioUnitParameterID, 256> ids{};
    UInt32 bytes = sizeof(ids);
    check(unit.getProperty(kAudioUnitProperty_ParameterList, ids.data(), &bytes), "Factory parameter IDs");
    const auto count = bytes / sizeof(ids.front());
    for (unsigned n = 0; n < count; ++n) {
        const auto id = ids[n];
        AudioUnitParameterInfo info{};
        float value{};
        bytes = sizeof(info);
        check(unit.getProperty(kAudioUnitProperty_ParameterInfo, &info, &bytes, id), "Factory parameter metadata");
        check(unit.getParameter(id, &value), "Factory value");
        std::cout << "parameter\t" << position << '\t' << id << '\t' << info.name << '\t' << info.unit
                  << '\t' << info.flags << '\t' << info.clumpID << '\t' << std::bit_cast<UInt32>(info.minValue)
                  << '\t' << std::bit_cast<UInt32>(info.maxValue) << '\t' << std::bit_cast<UInt32>(info.defaultValue)
                  << '\t' << std::bit_cast<UInt32>(value) << '\t' << parameterText(unit, id, nullptr) << '\n';
    }
}

int auditProgramMenu(const char* binary, bool includeParameters = false) {
    ProbeInstance unit(factoryFor(binary, false), description(false), false);
    CFArrayRef names = nullptr, presets = nullptr;
    AudioUnitParameterInfo info{};
    UInt32 bytes = sizeof(info);
    check(unit.getProperty(kAudioUnitProperty_ParameterInfo, &info, &bytes, 1), "Program info");
    bytes = sizeof(names);
    check(unit.getProperty(kAudioUnitProperty_ParameterValueStrings, &names, &bytes, 1), "Program menu");
    bytes = sizeof(presets);
    check(unit.getProperty(kAudioUnitProperty_FactoryPresets, &presets, &bytes), "Factory menu");
    const auto count = CFArrayGetCount(names);
    std::cout << "Program " << count << ", FactoryPresets " << CFArrayGetCount(presets) << '\n';
    if (count < 3 || count < CFArrayGetCount(presets) || info.unit != kAudioUnitParameterUnit_Indexed ||
        info.minValue != 0 || info.maxValue != count-1) throw std::runtime_error("Program omits factory slots");
    CFIndex factoryIndex = 0;
    for (unsigned i = 0; i < count; ++i) {
        auto name = static_cast<CFStringRef>(CFArrayGetValueAtIndex(names,i));
        if (CFEqual(name, CFSTR("Unavailable"))) {
            AudioUnitParameterEvent event{};
            event.scope = kAudioUnitScope_Global;
            event.parameter = 1;
            event.eventType = kParameterEvent_Immediate;
            event.eventValues.immediate = {0, static_cast<float>(i)};
            if (unit.setParameter(1, i) != kAudioUnitErr_InvalidParameterValue ||
                unit.schedule(&event, 1) != kAudioUnitErr_InvalidParameterValue)
                throw std::runtime_error("Reserved Program accepted");
            std::cout << "reserved\t" << i << "\tUnavailable\n";
            continue;
        }
        if (factoryIndex == CFArrayGetCount(presets)) throw std::runtime_error("Missing factory preset");
        const auto* preset = static_cast<const AUPreset*>(CFArrayGetValueAtIndex(presets, factoryIndex++));
        char title[80];
        if (!CFEqual(name, preset->presetName) || !CFStringGetCString(name,title,sizeof(title),kCFStringEncodingUTF8))
            throw std::runtime_error("Incorrect menu label");
        check(unit.setParameter(1, i), "Select Program");
        float actual = -1;
        check(unit.getParameter(1, &actual), "Program value");
        if (actual != i || parameterText(unit, 1, nullptr) != title || parameterText(unit, 1, &actual) != title ||
            valueFromText(unit, 1, title) != i) throw std::runtime_error("Program text/value mismatch");
        AUPreset current{};
        bytes = sizeof(current);
        check(unit.getProperty(kAudioUnitProperty_PresentPreset, &current, &bytes), "Current factory slot");
        bool ok = current.presetNumber == preset->presetNumber && CFEqual(current.presetName, name);
        CFRelease(current.presetName);
        if (!ok) throw std::runtime_error("Program selected a different factory slot");
        std::cout << i << '\t' << preset->presetNumber << '\t' << title << '\n';
        if (includeParameters) printFactoryParameters(unit, i);
    }
    if (factoryIndex != CFArrayGetCount(presets)) throw std::runtime_error("Unexpected factory preset");
    for (float v : {-1.0f, .5f, float(count), NAN})
        if (unit.setParameter(1,v) != kAudioUnitErr_InvalidParameterValue) throw std::runtime_error("Invalid Program accepted");
    CFRelease(names);
    CFRelease(presets);
    return 0;
}

enum class ClockPlan { Factory, Program, Extended, Hall };

int clockFactory(const char* binary, const char* output, ClockPlan plan, unsigned block = 256, bool omitSize = false) {
    if (block != 64 && block != 128 && block != 256) throw std::runtime_error("Use a clock block of 64, 128 or 256");
    // Keep the stimulus and edit positions at the same sample times.
    const unsigned scale = 256 / block;
    const unsigned blocks = 1000 * scale;
    ProbeInstance unit(factoryFor(binary, false), description(false), false);
    AuditSignal signal;
    AURenderCallbackStruct callback{AuditSignal::input, &signal};
    check(unit.setProperty(kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, &callback, sizeof(callback)), "Pull");
    check(unit.setProperty(kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, &block, sizeof(block)), "Block");
    check(unit.initialize(), "Initialize");
    if (const auto* selection = std::getenv("LEX480_ROM_SELECTION_FILE"); selection && *selection) {
        lex480::EditorState state{};
        UInt32 bytes = sizeof(state);
        check(unit.getProperty(lex480::editorStateProperty, &state, &bytes), "ROM readiness");
        if (!state.romReady) throw std::runtime_error("Clock trial requires loaded firmware");
    }
#ifdef LEX480_PROFILE_BLOCKS
    BlockProfile profiler(binary, output);
#endif
    mach_timebase_info_data_t clock{};
    mach_timebase_info(&clock);
    const double msPerTick = clock.numer / double(clock.denom) / 1e6;
    const auto period = static_cast<std::uint32_t>(block / 48.0 / msPerTick);
    struct Measurement { double cpu, wall, scheduled; };
    std::vector<Measurement> readings(blocks);
    std::array<float, 2 * maxFrames> planes{};
    std::atomic<unsigned> progress{0};
    std::atomic<bool> stop{false};
    std::atomic<OSStatus> recallError{noErr};
    unsigned recalls = 0;
    constexpr std::array<unsigned, 10> positions{2,22,23,7,1,10,0,22,23,3};
    struct ClockEdit { unsigned block, parameter; float value; };
    constexpr std::array<ClockEdit, 14> extended{{
        {50,1,38}, {115,49,38}, {187,49,0}, {260,49,37},
        {336,1,62}, {405,72,0}, {477,72,7}, {550,72,44},
        {625,1,61}, {710,1,1}, {795,1,38}, {850,52,.2f}, {903,52,1.2f}, {950,46,63},
    }};
    constexpr std::array<ClockEdit, 5> hall{{
        {50,45,31}, {240,45,0}, {430,45,30}, {620,3,61.71f}, {810,0,48},
    }};
    auto edits = plan == ClockPlan::Extended ? std::span<const ClockEdit>(extended)
        : plan == ClockPlan::Hall ? std::span<const ClockEdit>(hall) : std::span<const ClockEdit>();
    std::array<ClockEdit, extended.size()> withoutSize{};
    if (omitSize) {
        const auto end = std::copy_if(edits.begin(), edits.end(), withoutSize.begin(), [](const ClockEdit& edit) {
            return edit.parameter != 45 && edit.parameter != 49 && edit.parameter != 72;
        });
        edits = std::span(withoutSize.begin(), end);
    }
    std::thread control([&] {
        if (plan != ClockPlan::Factory) return;
        // SetFactoryPreset concurrently with a continuous scheduled render.
        for (auto number : {2, 11, 31, 7, 52, 10, 1, 11, 31, 3}) {
            const auto target = (50 + 85 * recalls) * scale;
            while (progress.load() < target && !stop.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (stop.load()) return;
            AUPreset p{number, nullptr};
            const auto status = unit.setProperty(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, &p, sizeof(p));
            if (status) { recallError.store(status); return; }
            ++recalls;
        }
    });
    const auto thread = mach_thread_self();
    thread_time_constraint_policy_data_t config{period, period*2/3, period, TRUE};
    auto policy = thread_policy_set(thread, THREAD_TIME_CONSTRAINT_POLICY, reinterpret_cast<thread_policy_t>(&config),
                                    THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    const auto origin = mach_absolute_time() + 2 * period;
    OSStatus status = noErr;
    for (unsigned i = 0; i < blocks && policy == KERN_SUCCESS && !status; ++i) {
        const auto due = origin + std::uint64_t{i}*period;
        mach_wait_until(due);
        progress.store(i);
        signal.hit = i % (23 * scale) == 0 ? i*block+32 : UINT32_MAX;
        AudioBuffers buffers{2, {{1, block*4, planes.data()}, {1, block*4, planes.data()+block}}};
        AudioTimeStamp ts{};
        ts.mFlags = kAudioTimeStampSampleTimeValid;
        ts.mSampleTime = i*block;
        AudioUnitRenderActionFlags flags = 0;
        const auto start = mach_absolute_time();
        const auto startCpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        const bool programEdit = plan == ClockPlan::Program && recalls < positions.size() && i == (50 + 85*recalls) * scale;
        const bool parameterEdit = recalls < edits.size() && i == edits[recalls].block * scale;
        if (programEdit || parameterEdit) {
            AudioUnitParameterEvent event{};
            event.scope = kAudioUnitScope_Global;
            event.parameter = parameterEdit ? edits[recalls].parameter : 1;
            event.eventType = kParameterEvent_Immediate;
            const auto value = parameterEdit ? edits[recalls].value : static_cast<float>(positions[recalls]);
            event.eventValues.immediate = {37, value};
            ++recalls;
            status = unit.schedule(&event, 1);
        }
        if (!status) {
#ifdef LEX480_PROFILE_BLOCKS
            profiler.frame.store(i * block, std::memory_order_release);
#endif
            status = unit.render(&flags, &ts, block, buffers.list());
#ifdef LEX480_PROFILE_BLOCKS
            profiler.frame.store(UINT32_MAX, std::memory_order_release);
#endif
        }
        const auto end = mach_absolute_time();
        readings[i] = {(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-startCpu)/1e6,
                       (end-start)*msPerTick, (end-due)*msPerTick};
    }
    thread_standard_policy_data_t normal{};
    thread_policy_set(thread, THREAD_STANDARD_POLICY, reinterpret_cast<thread_policy_t>(&normal), THREAD_STANDARD_POLICY_COUNT);
    mach_port_deallocate(mach_task_self(), thread);
    stop.store(true);
    control.join();
    check(status, "Clock render");
    check(recallError.load(), "Concurrent preset recall");
    if (policy != KERN_SUCCESS || recalls != (edits.empty() ? positions.size() : edits.size()))
        throw std::runtime_error("Incomplete clock trial");
    if (plan == ClockPlan::Extended) {
        float current;
        check(unit.getParameter(1, &current), "Program readback");
        if (current != 38) throw std::runtime_error("Final Random Hall recall failed");
        check(unit.getParameter(46, &current), "Random Hall RT Mid readback");
        if (current != 63) throw std::runtime_error("Final Random Hall RT Mid edit failed");
    }
    if (plan == ClockPlan::Hall) {
        float current;
        check(unit.getParameter(45, &current), "Large Hall Size readback");
        if (current != 30) throw std::runtime_error("Final Hall Size edit failed");
        check(unit.getParameter(0, &current), "Large Hall Pre-Delay readback");
        if (current != 48) throw std::runtime_error("Final Hall Pre-Delay edit failed");
    }
    std::ofstream out(output);
    out << "block,cpu_ms,wall_ms,scheduled_ms\n";
    for (unsigned i=0; i<blocks; ++i)
        out << i << ',' << readings[i].cpu << ',' << readings[i].wall << ',' << readings[i].scheduled << '\n';
    std::cout << unit.route() << ", " << recalls << " operations, " << blocks << " blocks\n";
    return 0;
}
