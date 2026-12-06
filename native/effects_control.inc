void Controller::appendEffects(unsigned parameter, bool startup) {
    EffectsControls::Words words;
    for (unsigned index = 0; index < words.size(); ++index) {
        const auto offset = 16 + 2 * index;
        words[index] = unsigned{record[offset]} * 256 + record[offset + 1];
    }
    effectsControls->append(parameter, words, startup,
        [&](unsigned processor, std::uint8_t command, unsigned first,
            std::initializer_list<std::uint8_t> data) {
            appendZ80(processor, command, data, static_cast<std::uint8_t>(first));
        });
}

void Controller::loadEffects(const rom::Images& images) {
    if (faderWords != EffectsControls::Words{}.size())
        throw std::runtime_error("Invalid Effects V4.10 factory record");
    const auto hostRom = std::span(images.host);
    effectsControls.emplace(hostRom);
    const auto romData = [hostRom](unsigned address, unsigned size) {
        return hostRom.subspan(address - rom::base, size);
    };
    constexpr std::array<unsigned, 2> programs{0x09b7b2, 0x09b998};
    for (unsigned processor : {1u, 0u}) {
        auto& cpu = slaves[processor].cpu;
        cpu.addZ80Call(0x0029, 0x00f8);
        cpu.resetZ80(images.z80);
        settleZ80(processor);
    }

    appendStandby(1);
    for (unsigned processor = 0; processor < slaves.size(); ++processor)
        appendZ80(processor, 0x01, {42});
    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        appendZ80(processor, 0x10, {0, 0x1c}, 2);
        appendZ80(processor, 0x10, {2, 0x1d}, 2);
    }
    appendZ80(0, 0x10, {0x4c, 0x18}, 2);
    appendZ80(1, 0x10, {0x4e, 0x19}, 2);
    for (unsigned parameter = 2; parameter < faderWords; ++parameter) appendEffects(parameter, true);
    for (unsigned processor = 0; processor < slaves.size(); ++processor)
        appendZ80(processor, 0x04, {});

    const auto idlePass = [&](unsigned processor) {
        advanceSlave<true>(processor, slaves[processor].tick + 1);
        settleZ80(processor);
    };
    for (unsigned index = 0; index < nativeCommandCount && !fault; ++index) {
        const auto& command = nativeCommands[index];
        auto& cpu = slaves[command.processor].cpu;
        if (command.opcode == 0x1a) cpu.putBytes(0x1b00, romData(0x08b336, 256));
        if (command.opcode == 0x01) {
            cpu.putBytes(0x1300, romData(0x08ae32, 1280));
            cpu.jump(0);
            cpu.setReg(cpu.registerIndex("I"), 0);
            cpu.setReg(cpu.registerIndex("R"), 0);
            cpu.interruptibleAt = INT64_MAX;
            settleZ80(command.processor);
            cpu.putBytes(mailbox + 2, romData(programs[command.processor], pageBytes));
        }
        sendZ80(command.processor, command.opcode, std::span(command.data).first(command.size), command.firstByte);
        settleZ80(command.processor);
        idlePass(command.processor);
    }
    nativeCommandCount = 0;
    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        for (unsigned pass = 0; pass < 128 && !fault; ++pass) idlePass(processor);
        auto& slave = slaves[processor];
        if (slave.cpu.value(0x4001, 1) != 1) fail("Effects Z80 did not enable I/O", processor);
        slave.active = slave.requestedPage = slave.cpu.value(0x4000, 1) & 1;
        slave.tick = slave.irqComplete = 0;
        slave.seenPeak.fill(-1);
    }
    dabFeedback = true;
}

bool Controller::editEffects() {
    if (nativeFamily != ControlFamily::Effects) return false;
    emit(cursor, -1, ParameterStart, 0, current.parameter, current.value, 2);
    appendEffects(current.parameter, false);
    advanceNativeEdit();
    return true;
}
