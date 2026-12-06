MasteringControls::Words Controller::masteringWords() const noexcept {
    MasteringControls::Words values{};
    for (unsigned index = 0; index < faderWords; ++index) {
        const auto offset = 16 + 2 * index;
        values[index] = static_cast<std::uint16_t>(unsigned{record[offset]} * 256 + record[offset + 1]);
    }
    return values;
}

void Controller::loadMastering(const rom::Images& images, unsigned program) {
    const bool stereo = program != 83;
    masteringFamily = stereo ? 0x0f : 0x82;
    if (faderWords != (stereo ? 18u : 17u))
        throw std::runtime_error("Invalid Mastering V4.10 factory record");
    if (stereo) {
        faderWords = 21;
        record.resize(16 + 2 * faderWords);
    }
    nativeXreg = 0x7fffff;

    const auto hostRom = std::span(images.host);
    masteringControls.emplace(hostRom, stereo);
    const auto romData = [hostRom](unsigned address, unsigned size) {
        return hostRom.subspan(address - rom::base, size);
    };
    const std::array<unsigned, 2> programs = stereo ? std::array{0x0a34e0u, 0x0a36c6u} :
                                                    std::array{0x0aa3bau, 0x0aa59cu};
    const unsigned objectProcessor = stereo ? 0 : 1;
    auto& object = slaves[objectProcessor].cpu;
    if (stereo) {
        object.addZ80BootWord(0x000c, 0x32, 0x4000);
        object.addZ80Call(0x0026, 0x00f8);
    } else {
        object.addZ80BootWord(0x0038, 0xc3, 0x003b);
    }

    const auto idlePass = [&](unsigned processor) {
        advanceSlave<true>(processor, slaves[processor].tick + 1);
        settleZ80(processor);
    };
    const auto setup = [&](unsigned processor, std::uint8_t command,
                           std::initializer_list<std::uint8_t> data = {}) {
        setupZ80(processor, command, data);
        if (stereo) idlePass(processor);
    };
    for (unsigned processor : {1u, 0u}) {
        auto& cpu = slaves[processor].cpu;
        cpu.resetZ80(images.z80);
        settleZ80(processor);
        setup(processor, 0x1f);
        cpu.putBytes(0x1b00, romData(0x08b336, 256));
        setup(processor, 0x1a);
    }
    if (fault) return;
    object.putBytes(0x0b00, stereo ? romData(0x06f9d8, 1024) : romData(0x091fda, 768));
    object.jump(0);
    object.setReg(object.registerIndex("I"), 0);
    object.setReg(object.registerIndex("R"), 0);
    object.interruptibleAt = INT64_MAX;
    settleZ80(objectProcessor);

    for (unsigned processor : {0u, 1u}) {
        slaves[processor].cpu.putBytes(mailbox + 2, romData(programs[processor], pageBytes));
        setup(processor, 0x01, {42});
    }
    masteringControls->appendSetup(masteringWords(),
        [&](unsigned processor, std::uint8_t command, unsigned first, std::span<const std::uint8_t> data) {
            appendZ80(processor, command, data, static_cast<std::uint8_t>(first));
        });
    for (unsigned index = 0; index < nativeCommandCount && !fault; ++index) {
        const auto& command = nativeCommands[index];
        sendZ80(command.processor, command.opcode, std::span(command.data).first(command.size), command.firstByte);
        settleZ80(command.processor);
        if (stereo) idlePass(command.processor);
    }
    nativeCommandCount = 0;
    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        auto& slave = slaves[processor];
        if (stereo) {
            for (unsigned pass = 0; pass < 128 && !fault; ++pass) idlePass(processor);
        } else {
            // PONS starts its noise shaper from the reference firmware's
            // post-load instruction boundary, with external DAB stopped.
            constexpr unsigned settlingInstructions = 8192;
            for (unsigned instruction = 0; instruction < settlingInstructions && !fault; ++instruction) {
                if (!slave.cpu.step()) return;
                slave.cpu.clearWrites();
            }
        }
        if (slave.cpu.value(0x4001, 1) != 1) fail("Mastering Z80 did not enable I/O", processor);
        slave.active = slave.requestedPage = slave.cpu.value(0x4000, 1) & 1;
        slave.tick = slave.irqComplete = 0;
        slave.seenPeak.fill(-1);
    }
    dabFeedback = true;
}

bool Controller::editMastering() {
    if (!masteringControls) return false;
    emit(cursor, -1, ParameterStart, 0, current.parameter, current.value, 2);
    masteringControls->appendParameter(current.parameter, masteringWords(), false,
        [&](unsigned processor, std::uint8_t command, unsigned first, std::span<const std::uint8_t> data) {
            appendZ80(processor, command, data, static_cast<std::uint8_t>(first));
        });
    advanceNativeEdit();
    return true;
}
