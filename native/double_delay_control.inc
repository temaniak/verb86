// Double Delay 6.2 control on a V4.10 HSP pair. Program bytes come from the
// imported ROM. The Z80 loader builds both writable microcode pages.
constexpr std::array<std::uint8_t, 4> delayTapSlots{0x0e, 0x10, 0x0c, 0x0e};
constexpr std::array<std::uint8_t, 2> fineDelaySlots{0x20, 0x22};
constexpr std::uint8_t delayFade = 2;
constexpr std::array<int, delayMaster + 1> delayWordLimits{
    106, 106, 106, 106, 106, 106, // Dry and tap levels
    maxDelayWord, maxDelayWord, maxDelayWord, maxDelayWord,
    49, 49, 198, 198, 198, 198, // Fine delays and feedback
    112, 112, 63, 63, 150 // Pan, roll-off and Master
};

unsigned delayPosition(unsigned word, unsigned parameter) noexcept {
    // The ROM treats preset words as signed and clamps to the fader range.
    return static_cast<unsigned>(std::clamp<int>(static_cast<std::int16_t>(word), 0, delayWordLimits[parameter]));
}

unsigned delayTapAddress(unsigned word, unsigned master) noexcept {
    // Keep individual sample positions until the next four-sample word.
    const auto scaled = word * 4 * (master + 50) / 100;
    const auto samples = scaled >= (maxDelayWord + 1) * 4 ? maxDelayWord * 4 : scaled;
    return 0xffffu - samples;
}

unsigned delayPresetWord(std::span<const std::uint8_t> record, unsigned parameter) noexcept {
    const unsigned offset = 16 + 2 * parameter;
    return delayPosition(unsigned{record[offset]} * 256 + record[offset + 1], parameter);
}

void Controller::sendZ80(unsigned processor, std::uint8_t command, std::span<const std::uint8_t> data,
                         unsigned firstByte) {
    auto& slave = slaves[processor];
    if (slave.irqPending || slave.irqReturn >= 0 || slave.cpu.value(mailbox, 1) != 0) {
        fail("Z80 mailbox is occupied", processor);
        return;
    }
    slave.cpu.putBytes(mailbox + firstByte, data);
    slave.cpu.put(mailbox, command, 1);
    slave.irqPending = true;
}

void Controller::settleZ80(unsigned processor) {
    auto& slave = slaves[processor];
    constexpr unsigned ready = 0x0023;
    constexpr unsigned limit = 250000;
    for (unsigned i = 0; i < limit && !fault; ++i) {
        if (slave.cpu.pc() == ready && slave.interruptDone(slave.tick)) return;
        advanceSlave<true>(processor, slave.tick + 1);
    }
    if (!fault) fail("Z80 did not reach the loader's ready loop", processor);
}

void Controller::setupZ80(unsigned processor, std::uint8_t command, std::initializer_list<std::uint8_t> data) {
    if (fault) return;
    sendZ80(processor, command, {data.begin(), data.size()});
    settleZ80(processor);
}

void Controller::loadDoubleDelay(const rom::Images& images) {
    constexpr unsigned standbyTable = 0x08b336;
    constexpr unsigned rotation = 42; // Machine A in the one-board stereo fixture.
    constexpr std::array<unsigned, 2> programs{0x0b17b0, 0x0b1992};
    const auto hostRom = std::span(images.host);
    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        auto& slave = slaves[processor];
        slave.cpu.resetZ80(images.z80);
        settleZ80(processor);
        setupZ80(processor, 0x1f);
        slave.cpu.putBytes(0x1b00, hostRom.subspan(standbyTable - rom::base, 0x100));
        setupZ80(processor, 0x1a);
        slave.cpu.putBytes(mailbox + 2, hostRom.subspan(programs[processor] - rom::base, pageBytes));
        setupZ80(processor, 0x01, {rotation});
    }

    const auto route = [&](unsigned processor, std::uint8_t slot, std::uint8_t port) {
        setupZ80(processor, 0x10, {0, slot, port});
    };
    route(0, 0x00, 0x1c); // ADC L
    route(1, 0x02, 0x1d); // ADC R
    route(0, 0x4c, 0x18); // Main L
    route(1, 0x4e, 0x19); // Main R
    route(0, 0x08, 0x11); // Read WET from the right processor
    route(0, 0x1c, 0x11);
    route(1, 0x0a, 0x10); // Read WET from the left processor
    route(1, 0x1e, 0x10);

    const auto coefficient = [&](unsigned processor, std::uint8_t command, std::uint8_t slot,
                                 std::uint8_t format, std::uint16_t value) {
        setupZ80(processor, command, {0, slot, format, 0, 0, static_cast<std::uint8_t>(value >> 8),
                                    static_cast<std::uint8_t>(value)});
    };

    // Factory gains, feedback and panning for the four delay lines.
    coefficient(0, 0x0a, 0x1e, 0x82, 0x0000);
    coefficient(1, 0x0a, 0x20, 0x82, 0x0000);
    coefficient(0, 0x0a, 0x16, 0x02, 0xff00);
    coefficient(1, 0x0a, 0x18, 0x02, 0xff00);
    coefficient(0, 0x0a, 0x14, 0x02, 0xa200);
    coefficient(1, 0x0a, 0x16, 0x02, 0xa200);

    const auto address = [&](unsigned processor, std::uint8_t slot, unsigned value) {
        setupZ80(processor, 0x08, {slot, static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value)});
    };
    const auto master = delayPresetWord(record, delayMaster);
    for (unsigned tap = 0; tap < delayTapSlots.size(); ++tap)
        address(tap % 2, delayTapSlots[tap], delayTapAddress(delayPresetWord(record, delay1L + tap), master));
    for (unsigned processor = 0; processor < fineDelaySlots.size(); ++processor)
        address(processor, fineDelaySlots[processor], 0x0034); // Fine Delay at the factory position

    coefficient(0, 0x0a, 0x06, 0x02, 0x408d);
    coefficient(1, 0x0a, 0x08, 0x02, 0x408d);
    coefficient(1, 0x0a, 0x0a, 0x22, 0x4d76);
    coefficient(0, 0x0a, 0x08, 0x02, 0x4d76);
    coefficient(1, 0x0c, 0x1e, 0x02, 0x0000);
    coefficient(0, 0x0c, 0x1a, 0x02, 0xffff);
    coefficient(1, 0x0c, 0x1c, 0x02, 0xffff);
    coefficient(0, 0x0c, 0x1c, 0x02, 0x0000);

    // L/R roll-off at Full Range.
    setupZ80(0, 0x1c, {0, 0x12, 0x02, 0, 0, 0xfc, 0, 0x10, 0x02});
    setupZ80(1, 0x1c, {0, 0x14, 0x02, 0, 0, 0xfc, 0, 0x12, 0x02});
    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        setupZ80(processor, 0x04); // Activate staging and copy it to the other page.
        auto& slave = slaves[processor];
        if (slave.cpu.value(0x4001, 1) != 1) fail("Double Delay Z80 did not enable I/O", processor);
        slave.active = slave.requestedPage = slave.cpu.value(0x4000, 1) & 1;
        slave.tick = slave.irqComplete = 0;
        slave.seenPeak.fill(-1);
    }
}

bool Controller::editDoubleDelay() {
    if (doubleDelayMode != Lex480DoubleDelayMode::Native || current.parameter > delayMaster) return false;
    const auto index = current.parameter;
    const auto value = delayPosition(current.value, index);
    const auto address = [this](unsigned processor, std::uint8_t slot, unsigned target) {
        delayCommands[delayCommandCount++] = {processor, 0x07, 1, 4,
            {slot, static_cast<std::uint8_t>(target >> 8), static_cast<std::uint8_t>(target), delayFade}};
    };
    const auto coefficient = [this](unsigned processor, std::uint8_t opcode, std::uint8_t slot,
                                    std::uint8_t format, unsigned gain) {
        // Live coefficient commands start at mailbox byte 2. Roll-off updates
        // the adjacent filter tap in the same command.
        const std::uint8_t size = opcode == 0x1b ? 8 : 6;
        delayCommands[delayCommandCount++] = {processor, opcode, 2, size,
            {slot, format, 0, 0, static_cast<std::uint8_t>(gain >> 8), static_cast<std::uint8_t>(gain),
             static_cast<std::uint8_t>(0x10 + 2 * processor), delayFade}};
    };

    if (index < delay1L) {
        constexpr std::array<std::uint8_t, 6> slots{0x1e, 0x20, 0x16, 0x18, 0x14, 0x16};
        constexpr unsigned gainTable = 0x0a6cec;
        const auto gain = value < 26 ? value : host.value(gainTable + value - 26, 1);
        const std::uint8_t format = index < 2 ? 0x82 : 0x02; // DRY uses the ADC input.
        coefficient(index % 2, 0x09, slots[index], format, gain << 8);
    } else if (index < firstFineDelay || index == delayMaster) {
        const auto master = delayPresetWord(record, delayMaster);
        const auto tap = [&](unsigned line) {
            const auto time = delayPresetWord(record, delay1L + line);
            address(line % 2, delayTapSlots[line], delayTapAddress(time, master));
        };
        if (index == delayMaster) {
            for (unsigned line = 0; line < delayTapSlots.size(); ++line) tap(line);
        } else {
            tap(index - delay1L);
        }
    } else if (index < firstDelayFeedback) {
        const auto processor = index - firstFineDelay;
        address(processor, fineDelaySlots[processor], 0x34 - value);
    } else if (index < firstDelayPan) {
        constexpr std::array<unsigned, 4> processors{0, 1, 1, 0};
        constexpr std::array<std::uint8_t, 4> slots{0x06, 0x08, 0x0a, 0x08};
        const auto line = index - firstDelayFeedback;
        const auto magnitude = value < 99 ? 99 - value : value - 99;
        const std::uint8_t format = value < 99 ? 0x22 : 0x02;
        coefficient(processors[line], 0x09, slots[line], format, 661 * magnitude);
    } else if (index < firstDelayRolloff) {
        // Interpolate the two original nine-point gain curves toward zero.
        constexpr std::array<unsigned, 2> panTables{0x0a6c6a, 0x0a6c7c};
        const auto panGain = [this, value](unsigned table) {
            if (value == 112) return host.value(table + 16, 2);
            const auto entry = table + 2 * (value / 14);
            const auto start = static_cast<int>(host.value(entry, 2));
            const auto end = static_cast<int>(host.value(entry + 2, 2));
            return static_cast<unsigned>(start + (end - start) * static_cast<int>(value % 14) / 14);
        };
        const bool left = index == firstDelayPan;
        coefficient(1, 0x0b, left ? 0x1e : 0x1c, 0x02, panGain(panTables[1]));
        coefficient(0, 0x0b, left ? 0x1a : 0x1c, 0x02, panGain(panTables[0]));
    } else {
        const auto processor = index - firstDelayRolloff;
        coefficient(processor, 0x1b, static_cast<std::uint8_t>(0x12 + 2 * processor), 0x02,
                    std::max(1u, value) << 10);
    }

    emit(cursor, -1, ParameterStart, 0, index, current.value, 2);
    advanceDoubleDelayEdit();
    return true;
}

void Controller::advanceDoubleDelayEdit() {
    if (nextDelayCommand == delayCommandCount) {
        nextDelayCommand = delayCommandCount = 0;
        editing = false;
        emit(cursor, -1, ParameterDone, 0, current.parameter, current.value, 2);
        return;
    }

    const auto& message = delayCommands[nextDelayCommand++];
    sendZ80(message.processor, message.opcode, std::span(message.data).first(message.size), message.firstByte);
    waitingSlave = message.processor;
}
