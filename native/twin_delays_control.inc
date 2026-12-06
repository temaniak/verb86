// Twin Delays control on a V4.10 HSP pair. Program bytes come from the
// imported ROM. The Z80 loader builds both writable microcode pages.
constexpr std::array<std::uint8_t, 4> delayTapSlots{0x0e, 0x10, 0x0c, 0x0e};
constexpr std::array<std::uint8_t, 2> fineDelaySlots{0x20, 0x22};
constexpr std::array<std::uint8_t, 6> delayLevelSlots{0x1e, 0x20, 0x16, 0x18, 0x14, 0x16};
constexpr std::array<unsigned, 4> delayFeedbackProcessors{0, 1, 1, 0};
constexpr std::array<std::uint8_t, 4> delayFeedbackSlots{0x06, 0x08, 0x0a, 0x08};
constexpr std::array<std::array<std::uint8_t, 2>, 2> delayPanSlots{{{0x1a, 0x1e}, {0x1c, 0x1c}}};
constexpr std::uint8_t delayFade = 2;
constexpr std::array<int, delayWords> delayWordLimits{
    106, 106, 106, 106, 106, 106, // Dry and tap levels
    maxDelayWord, maxDelayWord, maxDelayWord, maxDelayWord,
    49, 49, 198, 198, 198, 198, // Fine delays and feedback
    112, 112, 63, 63, 150 // Pan, roll-off and Master
};

std::uint32_t readDelayRom(std::span<const std::uint8_t> image, unsigned address, unsigned size) {
    if (address < rom::base || address - rom::base > image.size() - size)
        throw std::runtime_error("Twin Delays table exceeds the V4.10 ROM");
    std::uint32_t value = 0;
    for (auto byte : image.subspan(address - rom::base, size)) value = (value << 8) | byte;
    return value;
}

std::span<const std::uint8_t> twinDelaysRecord(const rom::Images& images, unsigned program) {
    constexpr unsigned firstBank6Slot = 0x21096;
    constexpr unsigned recordSize = 16 + 2 * delayWords;
    const auto hostRom = std::span(images.host);
    if (!rom::isTwinDelaysProgram(program)) throw std::runtime_error("Invalid Twin Delays factory number");
    const auto slot = program - rom::firstTwinDelaysProgram;
    const auto pointer = readDelayRom(hostRom, firstBank6Slot + 2 * slot, 2);
    const auto address = readDelayRom(hostRom, rom::base + 4 * pointer, 4);
    if (address < rom::base || address - rom::base > hostRom.size() - recordSize)
        throw std::runtime_error("Twin Delays record exceeds the V4.10 ROM");
    const auto preset = hostRom.subspan(address - rom::base, recordSize);
    if (preset[0] != 0 || preset[1] != 3 || preset[14] != 0 || preset[15] != delayWords)
        throw std::runtime_error("Invalid Twin Delays factory record");
    return preset;
}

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

unsigned Controller::delayLevel(unsigned position) const noexcept {
    return (position < 26 ? position : delayLevelCurve[position - 26]) << 8;
}

unsigned Controller::delayPan(unsigned processor, unsigned position) const noexcept {
    // Interpolate the original nine-point curve with signed truncation.
    const auto& curve = delayPanCurves[processor];
    if (position == 112) return curve.back();
    const auto segment = position / 14;
    const auto first = int{curve[segment]};
    const auto last = int{curve[segment + 1]};
    return static_cast<unsigned>(first + (last - first) * static_cast<int>(position % 14) / 14);
}

std::pair<std::uint8_t, unsigned> delayFeedback(unsigned position) noexcept {
    const bool negative = position < 99;
    return {negative ? 0x22 : 0x02, 661 * (negative ? 99 - position : position - 99)};
}

unsigned delayRolloff(unsigned position) noexcept { return std::max(1u, position) << 10; }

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

void Controller::loadTwinDelays(const rom::Images& images) {
    constexpr unsigned standbyTable = 0x08b336;
    constexpr unsigned rotation = 42; // Machine A in the one-board stereo fixture.
    constexpr std::array<unsigned, 2> programs{0x0b17b0, 0x0b1992};
    constexpr unsigned levelCurve = 0x0a6cec;
    constexpr std::array<unsigned, 2> panCurves{0x0a6c6a, 0x0a6c7c};
    const auto hostRom = std::span(images.host);
    std::copy_n(hostRom.begin() + levelCurve - rom::base, delayLevelCurve.size(), delayLevelCurve.begin());
    for (unsigned processor = 0; processor < delayPanCurves.size(); ++processor)
        for (unsigned i = 0; i < delayPanCurves[processor].size(); ++i)
            delayPanCurves[processor][i] = static_cast<std::uint16_t>(
                readDelayRom(hostRom, panCurves[processor] + 2 * i, 2));
    for (unsigned processor : {1u, 0u}) {
        auto& slave = slaves[processor];
        slave.cpu.resetZ80(images.z80);
        settleZ80(processor);
        setupZ80(processor, 0x1f);
        slave.cpu.putBytes(0x1b00, hostRom.subspan(standbyTable - rom::base, 0x100));
        setupZ80(processor, 0x1a);
    }
    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        slaves[processor].cpu.putBytes(mailbox + 2, hostRom.subspan(programs[processor] - rom::base, pageBytes));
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

    const auto setting = [&](unsigned parameter) { return delayPresetWord(record, parameter); };
    const auto coefficient = [&](unsigned processor, std::uint8_t command, std::uint8_t slot,
                                 std::uint8_t format, std::uint16_t value) {
        setupZ80(processor, command, {0, slot, format, 0, 0, static_cast<std::uint8_t>(value >> 8),
                                    static_cast<std::uint8_t>(value)});
    };

    for (unsigned i = 0; i < delayLevelSlots.size(); ++i)
        coefficient(i % 2, 0x0a, delayLevelSlots[i], i < 2 ? 0x82 : 0x02, delayLevel(setting(i)));

    const auto address = [&](unsigned processor, std::uint8_t slot, unsigned value) {
        setupZ80(processor, 0x08, {slot, static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value)});
    };
    const auto master = setting(delayMaster);
    for (unsigned tap = 0; tap < delayTapSlots.size(); ++tap)
        address(tap % 2, delayTapSlots[tap], delayTapAddress(setting(delay1L + tap), master));
    for (unsigned processor = 0; processor < fineDelaySlots.size(); ++processor)
        address(processor, fineDelaySlots[processor], 0x34 - setting(firstFineDelay + processor));

    for (unsigned line = 0; line < delayFeedbackSlots.size(); ++line) {
        const auto [format, gain] = delayFeedback(setting(firstDelayFeedback + line));
        coefficient(delayFeedbackProcessors[line], 0x0a, delayFeedbackSlots[line], format, gain);
    }
    for (unsigned pan = 0; pan < delayPanSlots.size(); ++pan)
        for (unsigned processor : {1u, 0u})
            coefficient(processor, 0x0c, delayPanSlots[pan][processor], 0x02,
                        delayPan(processor, setting(firstDelayPan + pan)));

    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        const auto gain = delayRolloff(setting(firstDelayRolloff + processor));
        setupZ80(processor, 0x1c, {0, static_cast<std::uint8_t>(0x12 + 2 * processor), 0x02, 0, 0,
                                    static_cast<std::uint8_t>(gain >> 8), 0,
                                    static_cast<std::uint8_t>(0x10 + 2 * processor), delayFade});
    }
    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        setupZ80(processor, 0x04); // Activate staging and copy it to the other page.
        auto& slave = slaves[processor];
        if (slave.cpu.value(0x4001, 1) != 1) fail("Twin Delays Z80 did not enable I/O", processor);
        slave.active = slave.requestedPage = slave.cpu.value(0x4000, 1) & 1;
        slave.tick = slave.irqComplete = 0;
        slave.seenPeak.fill(-1);
    }
}

bool Controller::editTwinDelays() {
    if (twinDelaysMode != Lex480TwinDelaysMode::Native) return false;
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
        const std::uint8_t format = index < 2 ? 0x82 : 0x02; // DRY uses the ADC input.
        coefficient(index % 2, 0x09, delayLevelSlots[index], format, delayLevel(value));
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
        const auto line = index - firstDelayFeedback;
        const auto [format, gain] = delayFeedback(value);
        coefficient(delayFeedbackProcessors[line], 0x09, delayFeedbackSlots[line], format, gain);
    } else if (index < firstDelayRolloff) {
        const auto pan = index - firstDelayPan;
        for (unsigned processor : {1u, 0u})
            coefficient(processor, 0x0b, delayPanSlots[pan][processor], 0x02, delayPan(processor, value));
    } else {
        const auto processor = index - firstDelayRolloff;
        coefficient(processor, 0x1b, static_cast<std::uint8_t>(0x12 + 2 * processor), 0x02,
                    delayRolloff(value));
    }

    emit(cursor, -1, ParameterStart, 0, index, current.value, 2);
    advanceTwinDelaysEdit();
    return true;
}

void Controller::advanceTwinDelaysEdit() {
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
