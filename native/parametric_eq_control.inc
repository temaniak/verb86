namespace {
struct EqTap {
    std::uint8_t address, format;
};

struct EqBandTaps {
    EqTap feedback, extraFeedback, compensation, extraCompensation, gain, gainExtension;
    std::array<EqTap, 4> frequency;
    std::uint8_t delay;
    unsigned tapOffset;
};

constexpr std::array<EqBandTaps, 2> eqBandTaps{{
    {{0x0d, 0x82}, {0x11, 0x22}, {0x29, 0x02}, {0x2b, 0x42}, {0x2f, 0x82}, {0x2d, 0x42},
     {{{0x13, 0x23}, {0x16, 0x03}, {0x19, 0x23}, {0x1c, 0x23}}}, 0x0f, 0},
    {{0x33, 0x82}, {0x35, 0x22}, {0x46, 0x02}, {0x48, 0x42}, {0x4c, 0x82}, {0x4a, 0x42},
     {{{0x39, 0x22}, {0x3b, 0x02}, {0x3d, 0x22}, {0x3f, 0x22}}}, 0x37, 10},
}};
}

unsigned Controller::eqWord(unsigned index, unsigned limit) const noexcept {
    const auto offset = 16 + 2 * index;
    const auto value = static_cast<std::int16_t>(unsigned{record[offset]} * 256 + record[offset + 1]);
    return static_cast<unsigned>(std::clamp<int>(value, 0, static_cast<int>(limit)));
}

void Controller::appendEqGain(unsigned processor, std::uint8_t opcode, std::uint8_t address,
                              std::uint8_t format, unsigned value) {
    appendZ80(processor, opcode, {address, format, static_cast<std::uint8_t>(value >> 24),
                                 static_cast<std::uint8_t>(value >> 16),
                                 static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value)}, 2);
}

void Controller::appendEqWait(unsigned processor) {
    appendZ80(processor, 0, {});
    if (!fault) nativeCommands[nativeCommandCount - 1].action = Z80Command::Action::WaitForEqFade;
}

void Controller::appendEqBand(unsigned band, bool startup) {
    const bool highBand = band % 2;
    const auto processor = band / 2;
    const auto source = processor && eqLinked() ? band - 2 : band;
    const EqSettings settings{eqWord(source, 51), highBand ? 0u : eqWord(15 + source / 2, 15),
                              eqWord(4 + 2 * source, highBand ? 14 : 16), eqWord(5 + 2 * source, 48)};
    auto& previous = eqSettings[band];
    if (previous == settings) return;
    const bool retune = previous.frequency != settings.frequency || previous.quality != settings.quality ||
        (previous.gain < 24 && settings.gain > 24) || (previous.gain > 24 && settings.gain < 24);
    const auto& taps = eqBandTaps[highBand];
    const auto coeff = parametricEqCurves->coefficients(settings, highBand);
    const auto post = [&](EqTap tap, unsigned value, bool immediate) {
        appendEqGain(processor, immediate ? 0x0a : 0x09, tap.address, tap.format, value);
    };
    const auto set = [&](EqTap tap, unsigned value) { post(tap, value, startup); };
    const auto lo = [](unsigned value) { return static_cast<std::uint8_t>(value); };
    if (retune) {
        if (startup) appendSlaveRam(processor, 0x0b66, {0xc3, 0x36, 0x0d});
        else post(taps.feedback, 0, false);
        post(taps.extraFeedback, 0, false);
        post(taps.gain, 0, false);
        post(taps.gainExtension, 0, false);
    }
    appendEqWait(processor);

    const bool shelf = settings.quality == 0;
    if (shelf && highBand) {
        set(taps.frequency[0], 0xff00);
        set(taps.frequency[1], 0xff00);
        set(taps.frequency[2], coeff.frequency);
        set(taps.frequency[3], coeff.frequency);
    } else {
        set(taps.frequency[0], coeff.frequency);
        if (!shelf && (startup || highBand || previous.frequency != settings.frequency ||
                       previous.quality != settings.quality || previous.fine != settings.fine)) {
            set(taps.frequency[1], coeff.adjustedFrequency);
            if (!startup && !highBand) {
                const auto low = lo(coeff.adjustedFrequency), high = lo(coeff.adjustedFrequency >> 8);
                appendSlaveRam(processor, 0x0b46, {low, high});
                appendSlaveRam(processor, 0x0b4a, {low, high});
            }
        }
        if (!startup && !highBand) {
            if (!shelf)
                appendSlaveRam(processor, 0x0b20, {lo(coeff.adjustedFrequency >> 8), lo(coeff.adjustedFrequency)});
            appendSlaveRam(processor, 0x0b55, {0});
        }
        if (shelf && startup) set(taps.frequency[1], coeff.adjustedFrequency);
        set(taps.frequency[2], coeff.frequency);
        set(taps.frequency[3], shelf ? 0 : coeff.frequency);
    }
    if (!highBand) {
        appendSlaveRam(processor, 0x0b20, {lo(coeff.adjustedFrequency >> 8), lo(coeff.adjustedFrequency)});
        appendSlaveRam(processor, 0x0b22, {0, lo(coeff.quality)});
    }
    set(taps.compensation, coeff.frequencyCompensation << 8);
    set(taps.extraCompensation, coeff.extraCompensation << 8);
    appendEqWait(processor);
    set(taps.feedback, coeff.feedback << 8);
    set(taps.extraFeedback, coeff.extraFeedback << 8);
    const auto format = static_cast<std::uint8_t>(2 ^ (coeff.cut ? 0x20 : 0));
    const auto offset = 0xffffu - taps.tapOffset - (coeff.cut && !(shelf && highBand) ? 1u : 0u);
    if (startup) {
        appendZ80(processor, 0x08, {taps.delay, lo(offset >> 8), lo(offset)});
        set({taps.delay, format}, 0xff00);
    } else {
        set({taps.delay, format}, 0xff00);
        appendZ80(processor, 0x07, {taps.delay, lo(offset >> 8), lo(offset), format});
    }
    set(taps.gain, coeff.gain);
    set(taps.gainExtension, coeff.gainExtension);
    previous = settings;
    if (!processor && eqLinked()) appendEqBand(band + 2, startup);
}

void Controller::appendEqLevel(bool startup) {
    const auto effective = std::clamp<int>(static_cast<int>(eqWord(12, 220) + eqWord(13, 31)) - 16, 0, 220);
    const auto gains = eqLevelCurves->level(static_cast<unsigned>(effective));
    constexpr std::array<EqTap, 3> levelTaps{{{0x08, 0x02}, {0x0b, 0x02}, {0x05, 0x03}}};
    for (unsigned processor = 0; processor < (masteringFamily == 0x32 ? 2u : 1u); ++processor) {
        const auto send = [&](unsigned stage, std::uint8_t opcode) {
            const auto tap = levelTaps[stage];
            appendEqGain(processor, opcode, tap.address, tap.format, gains[stage]);
        };
        if (startup) {
            for (unsigned stage : {0u, 1u, 2u}) send(stage, 0x0a);
        } else {
            for (unsigned stage : {2u, 0u, 1u})
                if (gains[stage] != eqLevelGains[stage]) send(stage, 0x09);
        }
    }
    eqLevelGains = gains;
}

void Controller::appendEqBalance(bool startup) {
    const auto [right, left] = eqLevelCurves->balance(eqWord(14, 255));
    const auto opcode = static_cast<std::uint8_t>(startup ? 0x0c : 0x0b);
    appendEqGain(1, opcode, 0x02, 0x82, right);
    appendEqGain(0, opcode, 0x00, 0x82, left);
}

void Controller::loadParametricEq(const rom::Images& images) {
    const bool stereo = nativeFamily == ControlFamily::StereoParametricEq;
    if (faderWords != 18) throw std::runtime_error("Invalid Parametric EQ V4.10 factory record");
    masteringFamily = stereo ? 0x32 : 0x70;
    parametricEqCurves.emplace(std::span(images.host));
    eqLevelCurves.emplace(std::span(images.host));
    nativeXreg = 0x7fffff;

    const auto hostRom = std::span(images.host);
    const auto romData = [hostRom](unsigned address, unsigned size) {
        return hostRom.subspan(address - rom::base, size);
    };
    for (unsigned processor : {1u, 0u}) {
        auto& cpu = slaves[processor].cpu;
        cpu.addZ80Call(0x0026, 0x00f8);
        cpu.resetZ80(images.z80);
        settleZ80(processor);
        setupZ80(processor, 0x1f);
        cpu.putBytes(0x1b00, romData(0x08b336, 256));
        setupZ80(processor, 0x1a);
    }
    const auto program = stereo ? std::array{0x0a1f2au, 0x0a2110u} : std::array{0x0a2b24u, 0x0a2d0au};
    for (unsigned processor : {0u, 1u}) {
        auto& cpu = slaves[processor].cpu;
        cpu.putBytes(0x0b00, romData(0x06f6d4, 768));
        cpu.jump(0);
        cpu.setReg(cpu.registerIndex("I"), 0);
        cpu.setReg(cpu.registerIndex("R"), 0);
        cpu.interruptibleAt = INT64_MAX;
        settleZ80(processor);
        cpu.putBytes(mailbox + 2, romData(program[processor], pageBytes));
        setupZ80(processor, 0x01, {42});
    }
    appendZ80(0, 0x10, {0x00, 0x1c}, 2);
    appendZ80(1, 0x10, {0x02, 0x1d}, 2);
    appendZ80(stereo ? 0 : 1, 0x10, {0x4c, 0x18}, 2);
    appendZ80(1, 0x10, {0x4e, 0x19}, 2);
    if (!stereo) appendZ80(1, 0x10, {0x04, 0x10}, 2);
    appendZ80(0, 0x28, {42, static_cast<std::uint8_t>(stereo ? 0x4b : 0xff),
                         static_cast<std::uint8_t>(stereo ? 0x18 : 0x1c), 0xf4,
                         0xff, 0xff, 0xff, 0xff, 0xff});
    appendZ80(1, 0x28, {42, static_cast<std::uint8_t>(stereo ? 0x4d : 0x03),
                         static_cast<std::uint8_t>(stereo ? 0x19 : 0x10), 0xff,
                         0xff, 0xff, 0xff, 0xff, 0xff});
    runEqStartupCommands();
    for (unsigned band = 0; band < eqSettings.size() && !fault; ++band) {
        eqSettings.fill({});
        appendEqBand(band, true);
        runEqStartupCommands();
    }
    appendEqLevel(true);
    if (stereo) appendEqBalance(true);
    for (unsigned processor : {0u, 1u}) appendZ80(processor, 0x04, {});
    runEqStartupCommands();
    for (auto& slave : slaves) {
        if (slave.cpu.value(0x4001, 1) != 1) fail("Parametric EQ Z80 did not enable I/O");
        slave.active = slave.requestedPage = slave.cpu.value(0x4000, 1) & 1;
        slave.tick = slave.irqComplete = 0;
    }
    dabFeedback = true;
}

void Controller::runEqStartupCommands() {
    constexpr unsigned maxInstructions = 250000;
    for (unsigned index = 0; index < nativeCommandCount && !fault; ++index) {
        const auto& command = nativeCommands[index];
        auto& slave = slaves[command.processor];
        if (command.action == Z80Command::Action::SlaveRam) {
            writeSlaveRam(command, true);
        } else if (command.action == Z80Command::Action::WaitForEqFade) {
            unsigned step = 0;
            while (slave.cpu.value(0x1f06, 1) && step++ < maxInstructions && !fault)
                advanceSlave<true>(command.processor, slave.tick + 1);
            if (!fault && slave.cpu.value(0x1f06, 1)) fail("Parametric EQ startup ramp did not finish", command.processor);
        } else {
            sendZ80(command.processor, command.opcode, std::span(command.data).first(command.size), command.firstByte);
            unsigned step = 0;
            while (!slave.interruptDone(slave.tick) && step++ < maxInstructions && !fault)
                advanceSlave<true>(command.processor, slave.tick + 1);
            if (!fault && !slave.interruptDone(slave.tick)) fail("Parametric EQ startup mailbox did not finish", command.processor);
        }
    }
    nativeCommandCount = 0;
}

bool Controller::applyEqCommands() {
    while (nextNativeCommand < nativeCommandCount) {
        const auto& command = nativeCommands[nextNativeCommand];
        if (command.action == Z80Command::Action::WaitForEqFade) {
            if (slaves[command.processor].cpu.value(0x1f06, 1)) return true;
        } else if (command.action == Z80Command::Action::SlaveRam) {
            writeSlaveRam(command, false);
        } else {
            return false;
        }
        ++nextNativeCommand;
    }
    return false;
}

bool Controller::editParametricEq() {
    if (!parametricEqCurves) return false;
    emit(cursor, -1, ParameterStart, 0, current.parameter, current.value, 2);
    const auto index = current.parameter;
    if (index < 12)
        appendEqBand(index < 4 ? index : (index - 4) / 2, false);
    else if (index == 12 || index == 13)
        appendEqLevel(false);
    else if (index == 14 && masteringFamily == 0x32)
        appendEqBalance(false);
    else if (index == 15 || index == 16)
        appendEqBand(2 * (index - 15), false);
    else if (index == 17 && masteringFamily == 0x32) {
        const unsigned first = eqLinked() ? 0 : 2;
        appendEqBand(first, false);
        appendEqBand(first + 1, false);
    }
    advanceNativeEdit();
    return true;
}
