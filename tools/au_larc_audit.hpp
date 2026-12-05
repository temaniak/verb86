// Runs in the stand-alone host, outside the realtime measurement. The plan is
// independent of the AU: its expected strings come from the 68008 display dump.
std::string parameterText(ProbeInstance& unit, unsigned id, const float* value) {
    AudioUnitParameterStringFromValue text{id, value, nullptr};
    UInt32 bytes = sizeof(text);
    check(unit.getProperty(kAudioUnitProperty_ParameterStringFromValue, &text, &bytes), "Read LARC string");
    char buffer[96];
    const bool ok = text.outString && CFStringGetCString(text.outString, buffer, sizeof(buffer), kCFStringEncodingASCII);
    if (text.outString) CFRelease(text.outString);
    if (!ok) throw std::runtime_error("Invalid LARC string");
    return buffer;
}

float valueFromText(ProbeInstance& unit, unsigned id, const std::string& label) {
    CFStringRef s = CFStringCreateWithCString(nullptr, label.c_str(), kCFStringEncodingASCII);
    AudioUnitParameterValueFromString request{id, s, 0};
    UInt32 bytes = sizeof(request);
    auto status = unit.getProperty(kAudioUnitProperty_ParameterValueFromString, &request, &bytes);
    if (s) CFRelease(s);
    check(status, "Parse LARC string");
    return request.outValue;
}

struct AuditSignal {
    static constexpr unsigned block = 256;
    unsigned frame = 0, hit = UINT32_MAX;
    static OSStatus input(void* ref, AudioUnitRenderActionFlags*, const AudioTimeStamp* t, UInt32,
                          UInt32 count, AudioBufferList* b) {
        const auto& self = *static_cast<const AuditSignal*>(ref);
        for (unsigned ch = 0; ch < 2; ++ch) {
            auto* p = static_cast<float*>(b->mBuffers[ch].mData);
            std::fill_n(p, count, 0.0f);
            const auto start = static_cast<unsigned>(t->mSampleTime);
            if (self.hit >= start && self.hit - start < count)
                p[self.hit - start] = ch ? 0.25f : 0.5f;
        }
        return noErr;
    }

    void run(ProbeInstance& unit, unsigned count, const std::string& capture) {
        if (!count || count % block) throw std::runtime_error("Invalid audit duration");
        hit = capture.empty() ? UINT32_MAX : frame + 32;
        std::ofstream out;
        if (!capture.empty()) out.open(capture, std::ios::binary);
        std::array<float, 2 * block> planes{};
        for (unsigned n = 0; n < count; n += block, frame += block) {
            AudioBuffers buffers{2, {{1, block * sizeof(float), planes.data()},
                                     {1, block * sizeof(float), planes.data() + block}}};
            AudioTimeStamp ts{};
            ts.mFlags = kAudioTimeStampSampleTimeValid;
            ts.mSampleTime = frame;
            AudioUnitRenderActionFlags flags = 0;
            check(unit.render(&flags, &ts, block, buffers.list()), "Audit render");
            if (!capture.empty()) {
                std::array<std::int32_t, 2 * block> pcm;
                for (unsigned i = 0; i < block; ++i) {
                    pcm[2*i] = std::lround(planes[i] * pcmScale);
                    pcm[2*i+1] = std::lround(planes[block+i] * pcmScale);
                }
                if (!out.write(reinterpret_cast<const char*>(pcm.data()), sizeof(pcm)))
                    throw std::runtime_error("Writing audit capture failed");
            }
        }
    }
};

int auditLarc(const char* binary, const char* planPath) {
    ProbeInstance unit(factoryFor(binary, false), description(false), false);
    checkControls(unit);
    for (unsigned group : {1u, 2u}) {
        AudioUnitParameterNameInfo name{group, kAudioUnitParameterName_Full, nullptr};
        UInt32 bytes = sizeof(name);
        check(unit.getProperty(kAudioUnitProperty_ParameterClumpName, &name, &bytes), "Clump name");
        const bool ok = name.outName && CFEqual(name.outName, group == 1 ? CFSTR("Large Hall 1.1") : CFSTR("Double Delay 6.2"));
        if (name.outName) CFRelease(name.outName);
        if (!ok) throw std::runtime_error("Incorrect program clump name");
    }
#ifdef LEX480_HALL_SIZE_CONTROL
    constexpr std::array metaControls{18u,44u,45u};
#else
    constexpr std::array metaControls{18u,44u};
#endif
    for (auto meta : metaControls) {
        std::array<AUDependentParameter, 4> depend{};
        UInt32 size = sizeof(depend);
        check(unit.getProperty(kAudioUnitProperty_DependentParameters, depend.data(), &size, meta), "Dependent parameters");
        const std::vector<unsigned> expected = meta == 44 ? std::vector<unsigned>{2, 6, 9, 10} : std::vector<unsigned>{3, 5};
        if (size != expected.size() * sizeof(AUDependentParameter)) throw std::runtime_error("Dependency count");
        for (unsigned i = 0; i < expected.size(); ++i)
            if (depend[i].mScope != kAudioUnitScope_Global || depend[i].mParameterID != expected[i])
                throw std::runtime_error("Wrong dependent fader");
    }
    AuditSignal signal;
    AURenderCallbackStruct pull{AuditSignal::input, &signal};
    check(unit.setProperty(kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, &pull, sizeof(pull)), "Audit input");
    const UInt32 maximum = AuditSignal::block;
    check(unit.setProperty(kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, &maximum, sizeof(maximum)), "Audit block");
    check(unit.initialize(), "Audit initialize");
    std::ifstream plan(planPath);
    if (!plan) throw std::runtime_error("Missing LARC audit plan");
    unsigned points = 0, states = 0;
    for (std::string line; std::getline(plan, line);) {
        std::istringstream fields(line);
        std::string op, label;
        unsigned id;
        if (!(fields >> op >> id)) throw std::runtime_error("Invalid LARC audit plan");
        try {
            if (op == "render") {
                std::getline(fields >> std::ws, label);
                signal.run(unit, id, label);
            } else if (op == "save-word" || op == "load-word") {
                std::getline(fields >> std::ws, label);
                float coordinate;
                if (op == "save-word") {
                    check(unit.getParameter(id, &coordinate), "Save parameter");
                    std::ofstream file(label, std::ios::binary);
                    if (!file.write(reinterpret_cast<const char*>(&coordinate), sizeof(coordinate)))
                        throw std::runtime_error("Saving host parameter failed");
                } else {
                    std::ifstream file(label, std::ios::binary);
                    if (!file.read(reinterpret_cast<char*>(&coordinate), sizeof(coordinate)))
                        throw std::runtime_error("Loading host parameter failed");
                    check(unit.setParameter(id, coordinate), "Restore parameter");
                }
            } else if (op == "class-info") {
                CFPropertyListRef state = nullptr;
                UInt32 size = sizeof(state);
                const auto status = unit.getProperty(kAudioUnitProperty_ClassInfo, &state, &size);
                if (!status && state) CFRelease(state);
                std::cout << "ClassInfo status " << status << '\n';
            } else {
                float value;
                if (!(fields >> value)) throw std::runtime_error("Missing parameter coordinate");
                std::getline(fields >> std::ws, label);
                if (op == "set") {
                    check(unit.setParameter(id, value), "Set fader");
                } else if (op == "bounds") {
                    AudioUnitParameterInfo info{};
                    UInt32 bytes = sizeof(info);
                    check(unit.getProperty(kAudioUnitProperty_ParameterInfo, &info, &bytes, id), "Fader bounds");
                    if (info.minValue != value || info.maxValue != std::stof(label)) throw std::runtime_error("Fader bounds differ");
                } else if (op == "point" || op == "check") {
                    if (op == "point") {
                        const float parsed = valueFromText(unit, id, label);
                        if (parameterText(unit, id, &parsed) != label) throw std::runtime_error("Inverse label mismatch");
                        check(unit.setParameter(id, value), "Set fader position");
                        ++points;
                    } else ++states;
                    float actual;
                    check(unit.getParameter(id, &actual), "Read fader");
                    if (actual != value || parameterText(unit, id, nullptr) != label ||
                        parameterText(unit, id, &value) != label || valueFromText(unit, id, label) != value)
                        throw std::runtime_error("Fader readback or round trip differs");
                } else throw std::runtime_error("Unknown audit operation");
            }
        } catch (const std::exception& e) { throw std::runtime_error(line + " -> " + e.what()); }
    }
    check(unit.uninitialize(), "Audit uninitialize");
    std::cout << unit.route() << '\n' << points << " positions, " << states << " state readbacks\n";
    return 0;
}
