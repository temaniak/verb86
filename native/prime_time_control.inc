// Prime Time III V4.10. The original host changes eight modulation controls
// through SRAM while the Z80 continues executing the original ramp code.
constexpr std::array<int, 18> primeWordLimits{
    12499, 12499, 198, 198, 198, 198, 255,
    30, 255, 999, 1999, 30, 255, 999, 1999, 63, 112, 112
};

unsigned Controller::primePosition(unsigned parameter) const noexcept {
    const auto offset = 16 + 2 * parameter;
    const auto raw = static_cast<std::int16_t>(unsigned{record[offset]} * 256 + record[offset + 1]);
    return static_cast<unsigned>(std::clamp<int>(raw, 0, primeWordLimits[parameter]));
}

void Controller::supplyPrimeSlaveRead() {
    auto& host = *legacyHost;
    const auto pc = host.pc();
    if (pc != 0x92a6a && pc != 0x92bcc && pc != 0x92cf2) return;
    const auto base = host.reg(hostA0);
    const unsigned id = base == slaveBus[1] ? 1 : 0;
    if (base != slaveBus[id]) {
        fail("Prime Time III modulation read outside slave RAM", base);
        return;
    }
    const auto offset = pc == 0x92a6a ? 0xb30 : 0xb31;
    host.copyTo(base + offset, slaves[id].cpu, offset, pc == 0x92a6a ? 2 : 1);
}

void Controller::applyPrimeModulation(unsigned processor, bool startup) {
    constexpr int catchUpSize = 1000;
    constexpr int catchUpThreshold = catchUpSize + 128;
    auto& slave = slaves[processor];
    auto& cpu = slave.cpu;
    const auto read = [&](unsigned address) {
        // Bounded factory preparation samples the aperture after one peer
        // instruction. Live edit reads share the edit's board boundary.
        if (startup) advanceSlave<true>(processor, slave.tick + 1);
        return static_cast<int>(cpu.value(address, 1));
    };
    const auto storeByte = [&](unsigned address, int value) {
        cpu.put(address, static_cast<std::uint8_t>(value), 1);
        if (!startup && traceEvents) emit(cursor, processor, HostRam, 0, address, static_cast<std::uint8_t>(value), 1);
    };
    const auto storeWord = [&](unsigned address, int value) {
        const auto word = static_cast<std::uint16_t>(value);
        const std::array<std::uint8_t, 2> bytes{static_cast<std::uint8_t>(word >> 8), static_cast<std::uint8_t>(word)};
        cpu.putBytes(address, bytes);
        if (!startup && traceEvents) emit(cursor, processor, HostRam, 0, address, word, 2);
    };

    const unsigned modulation = 7 + 4 * processor;
    const int maxShift = primePosition(modulation);
    const int period = 256 - static_cast<int>(primePosition(modulation + 1));
    const int halfWidth = maxShift * period * catchUpSize / 7680;
    const int window = maxShift == 0 ? 0 : std::max<int>(primePosition(modulation + 2), halfWidth);
    const int delaySamples = 4 * primePosition(processor);
    int target = 0xffff - (2000 + delaySamples);
    if (maxShift && delaySamples - window <= 10) target -= window + 10;
    target &= 0xffff;

    storeByte(0xb33, period);
    storeByte(0xb32, maxShift);
    storeWord(0xb3c, halfWidth);
    const int positionAndDirection = (read(0xb30) << 8) | static_cast<int>(cpu.value(0xb31, 1));
    const int position = (positionAndDirection + 127) & 0xff00;
    const bool rising = target >= position;
    const int expectedDirection = rising ? 1 : 0;
    const bool sameDirection = (positionAndDirection & 255) == expectedDirection;
    const bool distant = std::abs(target - position) > catchUpThreshold;
    const int lower = target - window + halfWidth;
    const int upper = target + window - halfWidth;
    const int temporary = target + (rising ? -catchUpSize : catchUpSize);

    if (sameDirection) {
        storeByte(0xb3f, distant ? 30 : 10);
        if (rising) {
            storeWord(0xb38, distant ? temporary : upper);
            storeWord(0xb3a, distant ? temporary : upper);
        } else {
            storeWord(0xb3a, distant ? temporary : lower);
            storeWord(0xb38, distant ? temporary : upper);
        }
        storeWord(0xb36, lower);
        storeWord(0xb34, upper);
        storeByte(0xb3e, 1);
        return;
    }

    if (distant) {
        storeByte(0xb3f, 30);
        // The opposite loop is active. Hand its current CP instructions a
        // temporary limit while installing the new window for the next turn.
        const auto limit = static_cast<std::uint16_t>(temporary);
        storeByte(rising ? 0xf43 : 0xda0, limit);
        storeByte(rising ? 0xf2d : 0xd8a, limit >> 8);
        storeByte(rising ? 0xf0c : 0xd69, 30);
    }
    storeWord(0xb36, lower);
    storeWord(0xb34, upper);
    if (read(0xb31) == expectedDirection) {
        storeWord(0xb3a, lower);
        storeWord(0xb38, upper);
        storeByte(0xb3e, 1);
    }
}

void Controller::appendPrimeControl(unsigned parameter, bool startup) {
    constexpr std::array<std::uint8_t, 4> feedbackSlots{0x1d, 0x1d, 0x20, 0x22};
    const auto position = primePosition(parameter);
    const auto gain = [&](unsigned processor, std::uint8_t opcode, std::uint8_t slot,
                          std::uint8_t format, unsigned value) {
        appendZ80(processor, opcode, {slot, format, 0, 0, static_cast<std::uint8_t>(value >> 8),
                  static_cast<std::uint8_t>(value)}, 2);
    };
    switch (parameter) {
    case 0: case 1:
        applyPrimeModulation(parameter, startup);
        break;
    case 2: case 3: case 4: case 5: {
        const auto [format, value] = delayFeedback(position);
        gain(parameter % 2, startup ? 0x0a : 0x09, feedbackSlots[parameter - 2], format, value);
        break;
    }
    case 6:
        for (unsigned processor : {0u, 1u}) {
            gain(processor, startup ? 0x0c : 0x0b, 0x48, 0x22, interpolateHallCurve(delayPanCurves[1], position, 255));
            gain(processor, startup ? 0x0c : 0x0b, 0x46, 0x02, interpolateHallCurve(delayPanCurves[0], position, 255));
        }
        break;
    case 7: case 8: case 9: case 11: case 12: case 13:
        if (!startup) applyPrimeModulation(parameter >= 11, false);
        break;
    case 10: case 14: {
        const unsigned address = 0x3cae - 4 * position;
        const std::array<std::uint8_t, 4> payload{0x46, static_cast<std::uint8_t>(address >> 8),
                                                static_cast<std::uint8_t>(address), 2};
        appendZ80(parameter == 14, startup ? 0x08 : 0x07, std::span(payload).first(startup ? 3 : 4));
        break;
    }
    case 15:
        for (unsigned processor : {0u, 1u})
            appendZ80(processor, startup ? 0x1c : 0x1b,
                      {0x18, 0x82, 0, 0, static_cast<std::uint8_t>(4 * std::max(1u, position)), 0, 0x1a, 2}, 2);
        break;
    case 16: case 17:
        gain(1, startup ? 0x0c : 0x0b, parameter == 16 ? 0x3e : 0x3c, 2, delayPan(1, position));
        gain(0, startup ? 0x0c : 0x0b, parameter == 16 ? 0x3c : 0x40, 2, delayPan(0, position));
        break;
    }
}

void Controller::loadPrimeTime(const rom::Images& images) {
    if (faderWords != primeWordLimits.size())
        throw std::runtime_error("Invalid Prime Time III V4.10 factory record");
    constexpr std::array<unsigned, 2> programAddresses{0x0aad8e, 0x0aaf74};
    constexpr unsigned standby = 0x08b336;
    constexpr unsigned programOverlay = 0x0922de;
    const auto hostRom = std::span(images.host);
    const auto romData = [hostRom](unsigned address, unsigned size) {
        return hostRom.subspan(address - rom::base, size);
    };
    for (unsigned processor : {0u, 1u})
        for (unsigned index = 0; index < delayPanCurves[processor].size(); ++index)
            delayPanCurves[processor][index] = static_cast<std::uint16_t>(
                readRomBigEndian(hostRom, 0x0a6c6a + 18 * processor + 2 * index, 2));

    const auto flush = [this] {
        for (unsigned index = 0; index < nativeCommandCount && !fault; ++index) {
            const auto& command = nativeCommands[index];
            auto& slave = slaves[command.processor];
            for (unsigned step = 0; slave.cpu.instructions < slave.cpu.interruptibleAt && step < 250000 && !fault; ++step)
                advanceSlave<true>(command.processor, slave.tick + 1);
            if (fault || slave.cpu.instructions < slave.cpu.interruptibleAt) {
                if (!fault) fail("Prime Time III startup command did not reach interrupt readiness", command.opcode);
                return;
            }
            // Some object handlers restore the main-loop entry on RETI. The
            // bounded factory loader then waits for the interrupted loop PC.
            const auto resume = command.opcode == 0x1f ? 0x0023u : slave.cpu.pc();
            const auto ready = [&] { return slave.interruptDone(slave.tick) && slave.cpu.pc() == resume; };
            sendZ80(command.processor, command.opcode, std::span(command.data).first(command.size), command.firstByte);
            for (unsigned step = 0; !ready() && step < 250000 && !fault; ++step)
                advanceSlave<true>(command.processor, slave.tick + 1);
            if (!fault && !ready()) fail("Prime Time III startup command did not finish", command.opcode);
        }
        nativeCommandCount = 0;
    };
    for (unsigned processor : {1u, 0u}) {
        auto& cpu = slaves[processor].cpu;
        // The modulation object replaces the original JP target at IM1.
        cpu.put(0x0038, 0xc3, 1);
        cpu.bindZ80ImmediateWord(0x0038);
        cpu.resetZ80(images.z80);
        settleZ80(processor);
        appendZ80(processor, 0x1f, {});
        flush();
        cpu.putBytes(0x1b00, romData(standby, 256));
        appendZ80(processor, 0x1a, {});
        flush();
    }
    for (unsigned processor : {0u, 1u}) {
        auto& cpu = slaves[processor].cpu;
        cpu.putBytes(0x0b00, romData(programOverlay, 1536));
        cpu.jump(0);
        cpu.setReg(cpu.registerIndex("I"), 0);
        cpu.setReg(cpu.registerIndex("R"), 0);
        cpu.interruptibleAt = INT64_MAX;
        settleZ80(processor);
        cpu.putBytes(mailbox + 2, romData(programAddresses[processor], pageBytes));
        appendZ80(processor, 0x01, {42});
        flush();
    }
    appendZ80(0, 0x10, {0x00, 0x1c}, 2);
    appendZ80(1, 0x10, {0x02, 0x1d}, 2);
    appendZ80(0, 0x10, {0x4c, 0x18}, 2);
    appendZ80(1, 0x10, {0x4e, 0x19}, 2);
    appendZ80(0, 0x10, {0x20, 0x11}, 2);
    appendZ80(0, 0x10, {0x40, 0x11}, 2);
    appendZ80(1, 0x10, {0x22, 0x10}, 2);
    appendZ80(1, 0x10, {0x3e, 0x10}, 2);
    appendZ80(0, 0x28, {0x2a, 0x3f, 0x11, 0xaf, 0xff, 0xff, 0xff, 0x46, 0x46});
    appendZ80(1, 0x28, {0x2a, 0x3d, 0x10, 0xff, 0xff, 0xff, 0xff, 0x46, 0x46});
    flush();
    for (unsigned parameter = 0; parameter < faderWords && !fault; ++parameter) {
        appendPrimeControl(parameter, true);
        flush();
    }
    appendZ80(0, 0x04, {});
    appendZ80(1, 0x04, {});
    flush();
    for (unsigned processor : {0u, 1u}) {
        auto& slave = slaves[processor];
        for (unsigned code = 0; code < 8192 && !fault; ++code)
            advanceSlave<true>(processor, slave.tick + 1);
        slave.active = slave.requestedPage = slave.cpu.value(0x4000, 1) & 1;
        slave.tick = slave.irqComplete = 0;
    }
    dabFeedback = true;
}

bool Controller::editPrimeTime() {
    if (nativeFamily != ControlFamily::PrimeTime) return false;
    emit(cursor, -1, ParameterStart, 0, current.parameter, current.value, 2);
    appendPrimeControl(current.parameter, false);
    advanceNativeEdit();
    return true;
}
