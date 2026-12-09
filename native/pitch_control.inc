constexpr std::array<int, 17> pitchWordLimits{
    9999, 9999, 198, 198, 255, 1, 23, 483, 64, 23, 483, 64, 32, 127, 1, 127, 1,
};

unsigned Controller::pitchPosition(unsigned parameter) const noexcept {
    const auto offset = 16 + 2 * parameter;
    const auto word = static_cast<std::int16_t>(unsigned{record[offset]} * 256 + record[offset + 1]);
    return static_cast<unsigned>(std::clamp<int>(word, 0, pitchWordLimits[parameter]));
}

void Controller::appendSlaveRam(unsigned processor, std::uint16_t address,
                                std::initializer_list<std::uint8_t> data) {
    appendZ80(processor, 0, data);
    if (fault) return;
    auto& write = nativeCommands[nativeCommandCount - 1];
    write.action = Z80Command::Action::SlaveRam;
    write.address = address;
}

void Controller::writeSlaveRam(const Z80Command& write, bool startup) {
    const auto bytes = std::span(write.data).first(write.size);
    slaves[write.processor].cpu.putBytes(write.address, bytes);
    if (startup) return;
    std::uint32_t value = 0;
    for (auto byte : bytes) value = value * 256 + byte;
    emit(cursor, write.processor, HostRam, 0, write.address, value, write.size);
}

void Controller::appendPitchSync(unsigned splice) {
    appendZ80(0, 0x29, {static_cast<std::uint8_t>(splice), 0});
    if (!fault) nativeCommands[nativeCommandCount - 1].action = Z80Command::Action::PitchSync;
}

void Controller::commitPitchReadout(const Z80Command& command) {
    for (unsigned channel = 0; channel < pitchDisplay.size(); ++channel) {
        if (command.data[2] & (1u << channel))
            pitchDisplay[channel] = std::uint16_t{command.data[1]} * 256u + command.data[0];
    }
}

void Controller::appendPitchShift(unsigned channel, bool glide) {
    const auto first = 6 + 3 * channel;
    unsigned magnitude;
    bool negative;
    if (glide) {
        const auto position = pitchPosition(first + 1);
        negative = position < 256;
        magnitude = negative ? 128 - position / 2 : position - 256;
    } else {
        const auto interval = pitchPosition(first);
        const auto fine = static_cast<int>(pitchPosition(first + 2)) - 32;
        const auto base = static_cast<int>(pitchIntervals[interval]);
        const auto step = (interval < 12 ? -base : base) + fine;
        negative = step < 0 || (step == 0 && interval < 12);
        magnitude = static_cast<unsigned>(std::abs(std::clamp(step, -128, 227)));
    }
    const bool mono = pitchPosition(5) != 0;
    const auto step = static_cast<std::uint8_t>(magnitude);
    const auto sign = static_cast<std::uint8_t>(negative);
    const unsigned processors = mono ? 1u << channel : channel == 0 ? 3u : 0u;
    const auto splice = std::min(pitchSplice, unsigned{negative ? pitchNegativeSplices[(magnitude + 7) / 8]
                                                               : pitchPositiveSplices[(magnitude + 14) / 16]});
    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        if (!(processors & (1u << processor))) continue;
        const auto upward = static_cast<std::uint8_t>(splice < 16 ? 16 - splice : 1);
        const auto downward = static_cast<std::uint8_t>(splice < 16 ? 1 : splice - 14);
        if (negative) {
            if (splice < 16) {
                appendSlaveRam(processor, 0x0d7e, {upward});
                appendSlaveRam(processor, 0x0d80, {downward});
            } else {
                appendSlaveRam(processor, 0x0d80, {downward});
                appendSlaveRam(processor, 0x0d7e, {upward});
            }
        } else if (splice < 16) {
            appendSlaveRam(processor, 0x0f2a, {upward});
            appendSlaveRam(processor, 0x0f2c, {upward});
            appendSlaveRam(processor, 0x0fe7, {downward});
            appendSlaveRam(processor, 0x0fe9, {downward});
        } else {
            appendSlaveRam(processor, 0x0f2c, {downward});
            appendSlaveRam(processor, 0x0fe9, {downward});
            appendSlaveRam(processor, 0x0f2a, {upward});
            appendSlaveRam(processor, 0x0fe7, {upward});
        }
    }
    for (unsigned processor = 0; processor < slaves.size(); ++processor)
        if (processors & (1u << processor)) appendSlaveRam(processor, 0x0b30, {step, sign});
    if ((pitchQueuedDisplay[channel] >> 8) != sign) appendPitchSync(pitchPosition(12));
    const auto displayMask = static_cast<std::uint8_t>(channel == 0 && !mono ? 3 : 1u << channel);
    for (unsigned side = 0; side < pitchQueuedDisplay.size(); ++side)
        if (displayMask & (1u << side)) pitchQueuedDisplay[side] = std::uint16_t{sign} * 256u + step;
    appendZ80(0, 0, {step, sign, displayMask});
    if (!fault) nativeCommands[nativeCommandCount - 1].action = Z80Command::Action::PitchReadout;
}

void Controller::appendPitchControl(unsigned parameter, bool startup) {
    const auto position = pitchPosition(parameter);
    switch (parameter) {
    case 0: case 1: {
        const auto address = 0xfbfau - 4 * position;
        const std::array<std::uint8_t, 4> payload{0x1a, static_cast<std::uint8_t>(address >> 8),
                                                static_cast<std::uint8_t>(address), 2};
        appendZ80(parameter, startup ? 0x08 : 0x07, std::span(payload).first(startup ? 3 : 4));
        break;
    }
    case 2: case 3: {
        const auto [format, gain] = delayFeedback(position);
        appendHallGain(parameter - 2, startup ? 0x0a : 0x09, 0x18, format, gain);
        break;
    }
    case 4:
        for (unsigned processor = 0; processor < slaves.size(); ++processor) {
            const std::uint8_t command = startup ? 0x0c : 0x0b;
            appendHallGain(processor, command, 0x48, 2, interpolateHallCurve(pitchMix[0], position, 255));
            appendHallGain(processor, command, 0x46, 2, interpolateHallCurve(pitchMix[1], position, 255));
        }
        break;
    case 5:
        if (!startup) appendPitchShift(0, false);
        break;
    case 6: case 7: case 8:
    case 9: case 10: case 11:
        appendPitchShift(parameter >= 9, parameter == 7 || parameter == 10);
        break;
    case 12:
        pitchSplice = position;
        appendPitchSync(position);
        break;
    default:
        // REF and MIR are used only when a MIDI note event arrives.
        break;
    }
}

void Controller::startNativePitchSync(std::uint8_t splice) {
    const std::array<std::uint8_t, 3> mailboxBytes{0x29, splice, 0};
    for (auto& slave : slaves) {
        if (slave.irqPending || slave.irqReturn >= 0 || slave.cpu.value(mailbox, 1)) {
            fail("Pitch synchronization encountered a busy mailbox");
            return;
        }
        slave.cpu.putBytes(mailbox, mailboxBytes);
    }
    // The host waits for WCO low and then high before latching both INT lines.
    pitchSyncEdge = (cursor / words + 1) * words;
}

void Controller::clockNativePitchSync() {
    if (cursor < pitchSyncEdge) return;
    pitchSyncEdge = 0;
    for (auto& slave : slaves) slave.irqPending = true;
    // The WCO latch releases the foreground controller. Each Z80 still
    // finishes its command independently, before accepting another mailbox.
    advanceNativeEdit();
}

bool Controller::applyPitchCommands() {
    while (nextNativeCommand < nativeCommandCount) {
        const auto& command = nativeCommands[nextNativeCommand];
        switch (command.action) {
        case Z80Command::Action::SlaveRam:
            writeSlaveRam(command, false);
            ++nextNativeCommand;
            break;
        case Z80Command::Action::PitchReadout:
            commitPitchReadout(command);
            ++nextNativeCommand;
            break;
        case Z80Command::Action::PitchSync:
            for (unsigned processor = 0; processor < slaves.size(); ++processor) {
                if (!slaves[processor].interruptDone(cursor)) {
                    waitingSlave = static_cast<int>(processor);
                    return true;
                }
            }
            startNativePitchSync(command.data[0]);
            ++nextNativeCommand;
            return true;
        default:
            return false;
        }
    }
    return false;
}

bool Controller::editPitch() {
    if (nativeFamily != ControlFamily::Pitch) return false;
    pitchQueuedDisplay = pitchDisplay;
    if (current.parameter == lex480LarcActionEdit) appendPitchSync(pitchPosition(12));
    else appendPitchControl(current.parameter, false);
    emit(cursor, -1, ParameterStart, 0, current.parameter, current.value, 2);
    advanceNativeEdit();
    return true;
}

void Controller::loadPitch(const rom::Images& images) {
    if (faderWords != pitchWordLimits.size()) throw std::runtime_error("Invalid Pitch Effects factory record");
    const auto hostRom = std::span(images.host);
    const auto romData = [hostRom](unsigned address, unsigned size) {
        return hostRom.subspan(address - rom::base, size);
    };
    const auto copy = [&](unsigned address, auto& data) {
        std::copy_n(romData(address, data.size()).begin(), data.size(), data.begin());
    };
    copy(0x09de74, pitchIntervals);
    copy(0x09dea0, pitchPositiveSplices);
    copy(0x09de8e, pitchNegativeSplices);
    for (unsigned index = 0; index < pitchMix[0].size(); ++index) {
        pitchMix[0][index] = readRomBigEndian(hostRom, 0x0a6c7c + 2 * index, 2);
        pitchMix[1][index] = readRomBigEndian(hostRom, 0x0a6c6a + 2 * index, 2);
    }
    appendStandby(1);
    for (unsigned processor = 0; processor < slaves.size(); ++processor) appendZ80(processor, 0x01, {42});
    appendZ80(0, 0x10, {0, 0x1c}, 2);
    appendZ80(1, 0x10, {2, 0x1d}, 2);
    appendZ80(0, 0x10, {0x4c, 0x18}, 2);
    appendZ80(1, 0x10, {0x4e, 0x19}, 2);
    appendZ80(0, 0x28, {0x4b, 0x18}, 2);
    appendZ80(1, 0x28, {0x4d, 0x19}, 2);
    for (unsigned parameter = 0; parameter < pitchWordLimits.size(); ++parameter) appendPitchControl(parameter, true);
    for (unsigned processor = 0; processor < slaves.size(); ++processor) appendZ80(processor, 0x04, {});

    loadZ80Program(images, {{{0x06c6f8, 1536}, {0x06c6f8, 1536}}}, {0x09d488, 0x09d66e});
}

void Controller::loadZ80Program(const rom::Images& images,
                                         std::array<std::pair<unsigned, unsigned>, 2> overlays,
                                         std::array<unsigned, 2> programs) {
    const auto hostRom = std::span(images.host);
    const auto romData = [hostRom](unsigned address, unsigned size) {
        return hostRom.subspan(address - rom::base, size);
    };
    for (unsigned processor : {1u, 0u}) {
        auto& cpu = slaves[processor].cpu;
        cpu.put(0x0038, 0xc3, 1);
        cpu.bindZ80ImmediateWord(0x0038);
        if (nativeFamily == ControlFamily::Doppler) {
            // Before the object replaces the main-loop call, it targets the standby routine.
            cpu.addZ80Call(0x0026, 0x00f8);
            if (processor == 0)
                for (auto address : {0x100cu, 0x1031u, 0x10ceu, 0x10f2u, 0x1103u})
                    cpu.bindZ80ImmediateWord(address);
        }
        cpu.resetZ80(images.z80);
        settleZ80(processor);
    }
    // Doppler completes its silent main-loop warmup before streamed DAB reads begin.
    const bool settledStartup = nativeFamily == ControlFamily::Doppler;
    const auto idlePass = [this](unsigned processor) {
        advanceSlave<true>(processor, slaves[processor].tick + 1);
        settleZ80(processor);
    };
    for (unsigned index = 0; index < nativeCommandCount && !fault; ++index) {
        const auto& command = nativeCommands[index];
        auto& cpu = slaves[command.processor].cpu;
        if (command.action == Z80Command::Action::SlaveRam) {
            writeSlaveRam(command, true);
        } else if (command.action == Z80Command::Action::PitchReadout) {
            commitPitchReadout(command);
        } else if (command.action == Z80Command::Action::PitchSync) {
            // The staged cold start prepares the paired command without a live word clock.
            for (auto& slave : slaves) slave.cpu.putBytes(mailbox + 1, std::span(command.data).first(2));
        } else {
            if (command.opcode == 0x1a) cpu.putBytes(0x1b00, romData(0x08b336, 256));
            if (command.opcode == 0x01) {
                const auto [address, size] = overlays[command.processor];
                cpu.putBytes(0x0b00, romData(address, size));
                cpu.jump(0);
                cpu.setReg(cpu.registerIndex("I"), 0);
                cpu.setReg(cpu.registerIndex("R"), 0);
                cpu.interruptibleAt = INT64_MAX;
                settleZ80(command.processor);
                cpu.putBytes(mailbox + 2, romData(programs[command.processor], pageBytes));
            }
            sendZ80(command.processor, command.opcode, std::span(command.data).first(command.size), command.firstByte);
            settleZ80(command.processor);
            if (settledStartup) idlePass(command.processor);
        }
    }
    nativeCommandCount = 0;
    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        if (settledStartup)
            for (unsigned pass = 0; pass < 128 && !fault; ++pass) idlePass(processor);
        auto& slave = slaves[processor];
        if (slave.cpu.value(0x4001, 1) != 1) fail("Z80 did not enable I/O after bounded startup", processor);
        slave.active = slave.requestedPage = slave.cpu.value(0x4000, 1) & 1;
        slave.tick = slave.irqComplete = 0;
        slave.seenPeak.fill(-1);
    }
    // Cold setup stops before the first live DAB read from the HSPs.
    dabFeedback = true;
}
