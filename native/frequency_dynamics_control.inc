namespace {
constexpr std::array<unsigned, 21> distressionLimits{
    899, 255, 255, 255, 18, 40, 7, 22, 255, 32, 36, 128, 255, 99, 255, 92, 255, 63, 92, 63, 255};
constexpr std::array<unsigned, 16> frequencyDynamicsLimits{
    899, 255, 92, 255, 18, 40, 7, 22, 255, 32, 36, 128, 255, 99, 255, 63};

constexpr auto distressionCurve() noexcept {
    std::array<std::uint8_t, 256> curve{};
    for (unsigned index = 0; index < curve.size(); ++index) {
        // Positive and negative samples index separate halves of the attenuation curve.
        const unsigned magnitude = index < 128 ? 2 * index : 2 * (256 - index);
        const unsigned shaped = magnitude <= 21 ? magnitude : magnitude * (277 - magnitude) / 256;
        const unsigned gain = magnitude ? 255 * shaped / magnitude : 255;
        curve[index] = static_cast<std::uint8_t>(127 - gain / 2);
    }
    return curve;
}
}

void Controller::appendFrequencyDynamics(unsigned parameter, bool startup) {
    const bool distression = nativeFamily == ControlFamily::FrequencyDistression;
    const auto at = 16 + 2 * parameter;
    const int raw = static_cast<std::int16_t>(unsigned{record[at]} * 256 + record[at + 1]);
    const auto limit = distression ? distressionLimits[parameter] : frequencyDynamicsLimits[parameter];
    const auto value = static_cast<unsigned>(std::clamp(raw, 0, static_cast<int>(limit)));
    const auto delay = [&](unsigned processor, std::uint8_t slot, unsigned address, std::uint8_t fade) {
        address = 0xffffu - address;
        const std::array<std::uint8_t, 4> payload{slot, static_cast<std::uint8_t>(address >> 8),
                                                static_cast<std::uint8_t>(address), fade};
        appendZ80(processor, startup ? 0x08 : 0x07, std::span(payload).first(startup ? 3 : 4));
    };
    const auto filter = [&](unsigned processor, std::uint8_t slot, std::uint8_t format,
                            unsigned coefficient, std::uint8_t pair, std::uint8_t fade) {
        appendZ80(processor, startup ? 0x1c : 0x1b,
                  {slot, format, 0, 0, static_cast<std::uint8_t>(coefficient >> 8),
                   static_cast<std::uint8_t>(coefficient), pair, fade}, 2);
    };
    unsigned crossover = value;
    if (value >= 45) crossover = 64 + 4 * (value - 45);
    else if (value >= 29) crossover = 30 + 2 * (value - 29);
    crossover <<= 8;
    const auto topCut = std::max(1u, value / 4) << 12;
    const unsigned processors = distression ? 1 : 2;

    switch (parameter) {
    case 0:
        for (unsigned id = 0; id < processors; ++id) {
            delay(id, 0x0b, 0x0066 + 4 * value, 0x42);
            delay(id, 0x19, 0x0fa1 + 4 * value, 0x42);
            delay(id, 0x21, 0x0066 + 4 * value, distression ? 0x22 : 0x02);
        }
        break;
    case 1:
        for (unsigned id = 0; id < processors; ++id)
            delay(id, distression ? 0x37 : 0x35, 0x2710 + value, 0x02);
        break;
    case 2:
        if (distression) {
            appendHallGain(1, startup ? 0x0a : 0x09, 0x31, 0x22, value << 8);
            appendHallGain(1, startup ? 0x0a : 0x09, 0x33, 0x62, value << 8);
        } else {
            for (unsigned id = 0; id < processors; ++id) {
                filter(id, 0x2b, 0x22, crossover, 0x29, 0x02);
                filter(id, 0x31, 0x22, crossover, 0x2f, 0x02);
            }
        }
        break;
    case 3: case 4: case 5: case 6: case 7: case 8:
    case 9: case 10: case 11: case 12: case 13:
        for (unsigned id = 0; id < processors; ++id) {
            const auto destination = 0x0b1d + parameter;
            slaves[id].cpu.put(destination, value, 1);
            if (!startup) emit(cursor, id, HostRam, 0x094f72, destination, value);
        }
        break;
    case 14:
        for (unsigned id = 0; id < processors; ++id) {
            const auto opcode = startup ? 0x0c : 0x0b;
            appendHallGain(id, opcode, distression ? 0x37 : 0x35, 0x02, interpolateHallCurve(hallMixCurves[1], value, 255));
            appendHallGain(id, opcode, 0x3c, 0x22, interpolateHallCurve(hallMixCurves[0], value, 255));
        }
        break;
    case 15:
        if (distression) {
            filter(0, 0x2d, 0x22, crossover, 0x2b, 0x02);
            filter(0, 0x33, 0x22, crossover, 0x31, 0x02);
        } else {
            for (unsigned id = 0; id < processors; ++id) {
                filter(id, 0x24, 0x01, topCut, 0x23, 0x01);
                filter(id, 0x26, 0x01, topCut, 0x25, 0x01);
            }
        }
        break;
    case 16:
        if (startup) {
            constexpr auto curve = distressionCurve();
            slaves[1].cpu.putBytes(0x0d00, curve);
        }
        break;
    case 17:
        filter(1, 0x2e, 0x01, topCut, 0x2d, 0x01);
        filter(1, 0x30, 0x01, topCut, 0x2f, 0x01);
        break;
    case 18:
        filter(1, 0x39, 0x22, crossover, 0x37, 0x02);
        break;
    case 19:
        filter(0, 0x1f, 0x22, std::max(1u, value) << 10, 0x21, 0x22);
        break;
    case 20:
        appendHallGain(1, startup ? 0x0a : 0x09, 0x35, 0x02, value << 8);
        break;
    }
}

void Controller::loadFrequencyDynamics(const rom::Images& images) {
    const bool distression = nativeFamily == ControlFamily::FrequencyDistression;
    if (faderWords != (distression ? distressionLimits.size() : frequencyDynamicsLimits.size()))
        throw std::runtime_error("Invalid frequency dynamics V4.10 factory record");
    const auto hostRom = std::span(images.host);
    const auto romData = [hostRom](unsigned address, unsigned size) {
        return hostRom.subspan(address - rom::base, size);
    };
    for (unsigned curve = 0; curve < hallMixCurves.size(); ++curve)
        for (unsigned index = 0; index < hallMixCurves[curve].size(); ++index)
            hallMixCurves[curve][index] = static_cast<std::uint16_t>(
                readRomBigEndian(hostRom, 0x0a6c6a + 18 * curve + 2 * index, 2));

    for (unsigned processor : {1u, 0u}) {
        auto& cpu = slaves[processor].cpu;
        cpu.resetZ80(images.z80);
        settleZ80(processor);
        setupZ80(processor, 0x1f);
        cpu.putBytes(0x1b00, romData(0x08b336, 256));
        setupZ80(processor, 0x1a);
    }
    const std::array<unsigned, 2> programs = distression ? std::array{0x0af3b6u, 0x0af59cu}
                                                          : std::array{0x0b00ceu, 0x0b02b4u};
    for (unsigned id : {0u, 1u}) {
        auto& cpu = slaves[id].cpu;
        const bool distortionBoard = distression && id == 1;
        cpu.putBytes(0x0b00, romData(distortionBoard ? 0x094488 : 0x093d84, distortionBoard ? 1024 : 1792));
        cpu.jump(0);
        cpu.setReg(cpu.registerIndex("I"), 0);
        cpu.setReg(cpu.registerIndex("R"), 0);
        cpu.interruptibleAt = INT64_MAX;
        settleZ80(id);
        cpu.putBytes(mailbox + 2, romData(programs[id], pageBytes));
        setupZ80(id, 0x01, {42});
    }
    const auto flush = [this] {
        for (unsigned index = 0; index < nativeCommandCount && !fault; ++index) {
            const auto& command = nativeCommands[index];
            sendZ80(command.processor, command.opcode, std::span(command.data).first(command.size), command.firstByte);
            settleZ80(command.processor);
        }
        nativeCommandCount = 0;
    };
    appendZ80(0, 0x10, {0, 0x1c}, 2);
    appendZ80(distression ? 0 : 1, 0x10, {2, 0x1d}, 2);
    appendZ80(0, 0x10, {0x4c, 0x18}, 2);
    appendZ80(distression ? 0 : 1, 0x10, {0x4e, 0x19}, 2);
    if (distression) {
        appendZ80(0, 0x10, {0x14, 0x11}, 2);
        appendZ80(1, 0x10, {0x1a, 0x10}, 2);
        appendZ80(0, 0x28, {42, 0x13, 0x11, 0xff, 0x9b, 0xcf, 0x99, 0xff, 0x5e});
        appendZ80(1, 0x28, {42, 0x19, 0x10, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff});
    } else {
        appendZ80(0, 0x28, {42, 0x4b, 0x18, 0xff, 0x9b, 0xff, 0x99, 0xff, 0x5e});
        appendZ80(1, 0x28, {42, 0x4d, 0x19, 0xff, 0xff, 0x9b, 0x99, 0xff, 0x5e});
    }
    flush();
    for (unsigned parameter = 0; parameter < faderWords && !fault; ++parameter) {
        appendFrequencyDynamics(parameter, true);
        flush();
    }
    setupZ80(0, 0x04);
    setupZ80(1, 0x04);
    for (auto& slave : slaves) {
        slave.active = slave.requestedPage = slave.cpu.value(0x4000, 1) & 1;
        slave.tick = slave.irqComplete = 0;
    }
    // The Distression board receives the processed signal, with peak DMA on HSP0 only.
    peakSubscribers = distression ? 1 : 3;
    dabFeedback = true;
}

bool Controller::editFrequencyDynamics() {
    if (!usesFrequencyDynamicsControl()) return false;
    emit(cursor, -1, ParameterStart, 0, current.parameter, current.value, 2);
    appendFrequencyDynamics(current.parameter, false);
    advanceNativeEdit();
    return true;
}
