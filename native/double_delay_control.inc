// Double Delay 6.2 control on a V4.10 HSP pair. Program bytes come from the
// imported ROM. The Z80 loader builds both writable microcode pages.
unsigned delayTapAddress(unsigned word, unsigned master) noexcept {
    // Scale samples before truncating. Fine Delay addresses a separate tap.
    const auto samples = std::min(maxDelayWord * 4, word * 4 * (master + 50) / 100);
    return 0xffffu - samples;
}

unsigned delayPresetWord(std::span<const std::uint8_t> record, unsigned parameter) noexcept {
    const unsigned offset = 16 + 2 * parameter;
    return unsigned{record[offset]} * 256 + record[offset + 1];
}

void Controller::sendZ80(unsigned processor, std::uint8_t command, std::span<const std::uint8_t> data) {
    auto& slave = slaves[processor];
    if (slave.irqPending || slave.irqReturn >= 0 || slave.cpu.value(mailbox, 1) != 0) {
        fail("Z80 mailbox is occupied", processor);
        return;
    }
    slave.cpu.putBytes(mailbox + 1, data);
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
    const auto time = [&](unsigned parameter) { return delayTapAddress(delayPresetWord(record, parameter), master); };
    address(0, 0x0e, time(delay1L));
    address(1, 0x10, time(7));
    address(0, 0x0c, time(8));
    address(1, 0x0e, time(9));
    address(0, 0x20, 0x0034); // Fine Delay L at the factory position
    address(1, 0x22, 0x0034); // Fine Delay R at the factory position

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
    if (doubleDelayMode != Lex480DoubleDelayMode::Native || current.parameter != delay1L) return false;
    const auto master = delayPresetWord(record, delayMaster);
    if (current.value > maxDelayWord || master > 150) return false;

    const auto address = delayTapAddress(current.value, master);
    constexpr unsigned left = 0;
    constexpr std::uint8_t slot = 0x0e, fade = 2;
    const std::array<std::uint8_t, 4> tap{slot, static_cast<std::uint8_t>(address >> 8),
                                         static_cast<std::uint8_t>(address), fade};
    emit(cursor, -1, ParameterStart, 0, current.parameter, current.value, 2);
    sendZ80(left, 0x07, tap);
    waitingSlave = left;
    nativeDelayEdit = true;
    return true;
}
