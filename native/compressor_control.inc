namespace {
constexpr std::array<unsigned, 9> compressorWordLimits{2399, 254, 24, 40, 7, 22, 254, 24, 70};
}

void Controller::appendCompressor(unsigned parameter, bool startup) {
    const auto at = 16 + 2 * parameter;
    const int raw = static_cast<std::int16_t>(unsigned{record[at]} * 256 + record[at + 1]);
    const auto value = static_cast<unsigned>(std::clamp(raw, 0, static_cast<int>(compressorWordLimits[parameter])));
    if (parameter == 0) {
        constexpr std::array<unsigned, 2> slots{0x0b, 0x13};
        constexpr std::array<unsigned, 2> origins{0xff9b, 0x8acf};
        for (unsigned index = 0; index < slots.size(); ++index) {
            const unsigned address = origins[index] - 4 * value;
            const std::array<std::uint8_t, 4> payload{static_cast<std::uint8_t>(slots[index]),
                static_cast<std::uint8_t>(address >> 8), static_cast<std::uint8_t>(address), 0x42};
            appendZ80(0, startup ? 0x08 : 0x07, std::span(payload).first(startup ? 3 : 4));
        }
        return;
    }
    constexpr std::array<std::uint8_t, 8> slots{0x03, 0x09, 0x1b, 0x1e, 0x20, 0x22, 0x24, 0x26};
    appendZ80(0, startup ? 0x0a : 0x09, {slots[parameter - 1], 2, 0, 0, static_cast<std::uint8_t>(value), 0}, 2);
}

void Controller::loadCompressor(const rom::Images& images) {
    if (faderWords != compressorWordLimits.size())
        throw std::runtime_error("Invalid Compressor V4.10 factory record");
    const auto hostRom = std::span(images.host);
    const auto romData = [hostRom](unsigned address, unsigned size) {
        return hostRom.subspan(address - rom::base, size);
    };
    for (unsigned processor : {1u, 0u}) {
        auto& cpu = slaves[processor].cpu;
        cpu.resetZ80(images.z80);
        settleZ80(processor);
        setupZ80(processor, 0x1f);
        cpu.putBytes(0x1b00, romData(0x08b336, 256));
        setupZ80(processor, 0x1a);
    }
    auto& cpu = slaves[0].cpu;
    cpu.putBytes(0x0b00, romData(0x07389e, 1920));
    cpu.jump(0);
    cpu.setReg(cpu.registerIndex("I"), 0);
    cpu.setReg(cpu.registerIndex("R"), 0);
    cpu.interruptibleAt = INT64_MAX;
    settleZ80(0);
    cpu.putBytes(mailbox + 2, romData(0x0a5406, pageBytes));
    setupZ80(0, 0x01, {42});
    appendZ80(0, 0x10, {0, 0x1c}, 2);
    appendZ80(0, 0x10, {2, 0x1d}, 2);
    appendZ80(0, 0x10, {0x4c, 0x18}, 2);
    appendZ80(0, 0x10, {0x4e, 0x19}, 2);
    appendZ80(0, 0x28, {42, 0x4d, 0x19, 0xff, 0x9b, 0xcf, 0x9b, 0xff, 0xcf});
    for (unsigned parameter = 0; parameter < faderWords; ++parameter) appendCompressor(parameter, true);
    appendZ80(0, 0x04, {});
    appendZ80(1, 0x20, {});
    for (unsigned index = 0; index < nativeCommandCount && !fault; ++index) {
        const auto& command = nativeCommands[index];
        sendZ80(command.processor, command.opcode, std::span(command.data).first(command.size), command.firstByte);
        settleZ80(command.processor);
    }
    nativeCommandCount = 0;
    for (auto& slave : slaves) {
        slave.active = slave.requestedPage = slave.cpu.value(0x4000, 1) & 1;
        slave.tick = slave.irqComplete = 0;
    }
    dabFeedback = true;
}

bool Controller::editCompressor() {
    if (nativeFamily != ControlFamily::Compressor) return false;
    emit(cursor, -1, ParameterStart, 0, current.parameter, current.value, 2);
    appendCompressor(current.parameter, false);
    advanceNativeEdit();
    return true;
}
