constexpr std::uint8_t hallWcsRotation = 42;
constexpr unsigned hallSize = 0;
constexpr unsigned hallMix = 1;
constexpr unsigned hallRtMid = 2;
constexpr unsigned hallBassMultiply = 3;
constexpr unsigned hallPreDelay = 4;
constexpr unsigned hallSpread = 5;
constexpr unsigned hallShape = 6;
constexpr unsigned hallFirstEcho = 7;
constexpr unsigned hallFirstFilter = 19;
constexpr unsigned hallDiffusion = 22;
constexpr unsigned hallDecayOptimization = 23;
constexpr std::array<int, 24> hallWordLimits{
    31, 255, 63, 9, 255, 255, 255,
    255, 26, 255, 26, 255, 26, 255, 26, 255, 26, 255, 26,
    63, 63, 63, 99, 19,
};

void Controller::loadHallControls(const rom::Images& images, unsigned offset) {
    constexpr unsigned spreadData = 0x09b476;
    const auto read = [&](unsigned address, unsigned size) {
        return readRomBigEndian(images.host, address, size);
    };
    const auto byte = [&](unsigned address) { return static_cast<std::uint8_t>(read(address, 1)); };
    const auto word = [&](unsigned address) { return static_cast<std::uint16_t>(read(address, 2)); };
    const auto loadGainRoutes = [&](auto& routes, unsigned start) {
        for (unsigned index = 0; index < routes.size(); ++index) {
            const auto address = start + offset + 4 * index;
            routes[index] = {byte(address), byte(address + 1), byte(address + 2), byte(address + 3)};
        }
    };
    hallSpreadBias = read(spreadData + offset, 2);
    for (unsigned index = 0; index < hallTaps.size(); ++index) {
        const auto address = spreadData + offset + 8 + 6 * index;
        const auto processor = read(address, 1);
        if (processor >= slaves.size()) throw std::runtime_error("Invalid Large Hall tap route");
        hallTaps[index] = {
            static_cast<std::uint8_t>(processor), static_cast<std::uint8_t>(read(address + 1, 1)),
            static_cast<std::uint16_t>(read(address + 2, 2)), static_cast<std::uint16_t>(read(address + 4, 2))};
    }
    for (unsigned index = 0; index < hallMixRoutes.size(); ++index) {
        const auto address = 0x09b438 + offset + 4 * index;
        hallMixRoutes[index] = {byte(address), byte(address + 1), byte(address + 2),
                                static_cast<std::uint8_t>(index % 2)};
    }
    loadGainRoutes(hallMidRoutes, 0x09b450);
    loadGainRoutes(hallBassRoutes, 0x09b46a);
    loadGainRoutes(hallShapeRoutes, 0x09b4bc);
    for (unsigned index = 0; index < hallMixCurves.size(); ++index)
        for (unsigned point = 0; point < hallMixCurves[index].size(); ++point)
            hallMixCurves[index][point] = word(0x0a6c7c - 18 * index + 2 * point);
    for (unsigned index = 0; index < hallShapeCurves.size(); ++index)
        for (unsigned point = 0; point < hallShapeCurves[index].size(); ++point)
            hallShapeCurves[index][point] = word(0x0a6a2a + 18 * index + 2 * point);
    for (unsigned index = 0; index < hallEchoes.size(); ++index) {
        const auto address = 0x09b4e4 + offset + 10 * index;
        hallEchoes[index] = {byte(address), byte(address + 1), byte(address + 8),
                            byte(address + 4), word(address + 2)};
    }
    for (unsigned index = 0; index < hallEchoLevels.size(); ++index)
        hallEchoLevels[index] = byte(0x0a6cd0 + index);
    for (unsigned index = 0; index < hallFilters.size(); ++index) {
        const auto address = 0x09b522 + offset + 18 * (index / 2) + 8 * (index % 2);
        hallFilters[index] = {byte(address), byte(address + 1), byte(address + 2),
                              byte(address + 5), byte(address + 6)};
    }
    constexpr unsigned diffusionRoutes = 0x09b558;
    hallDiffusionCount = byte(diffusionRoutes + offset - 2);
    if (!hallDiffusionCount || hallDiffusionCount > hallDiffusionRoutes.size())
        throw std::runtime_error("Invalid Hall diffusion route count");
    for (unsigned index = 0; index < hallDiffusionCount; ++index) {
        const auto address = diffusionRoutes + offset + 10 * index;
        hallDiffusionRoutes[index] = {
            {byte(address), byte(address + 1), byte(address + 2), byte(address + 7), byte(address + 8)},
            byte(address + 4), byte(address + 5)};
    }
    for (unsigned index = 0; index < hallReverbTimes.size(); ++index) {
        hallReverbTimes[index] = word(0x0a6d9a + 2 * index);
        if (hallReverbTimes[index] == 0) throw std::runtime_error("Invalid Large Hall decay time");
    }
    for (unsigned index = 0; index < hallBassFactors.size(); ++index) {
        hallBassFactors[index] = byte(0x0a6e1a + index);
        if (hallBassFactors[index] == 0) throw std::runtime_error("Invalid Large Hall bass factor");
    }
    for (unsigned index = 0; index < hallDecayTaps.size(); ++index) {
        const auto address = diffusionRoutes + offset + 10 * hallDiffusionCount + 8 + 10 * index;
        const auto low = byte(address + 4), high = byte(address + 5);
        hallDecayTaps[index] = {byte(address), {static_cast<std::uint8_t>(index % 3), byte(address + 1),
                                byte(address + 2), low, high, byte(address + 7), byte(address + 8), low, high}};
    }
}

void Controller::appendHallGain(unsigned processor, std::uint8_t opcode, std::uint8_t slot,
                                std::uint8_t format, unsigned value) {
    appendZ80(processor, opcode, {slot, format, 0, 0,
              static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value)}, 2);
}

unsigned interpolateHallCurve(const std::array<std::uint16_t, 9>& curve, unsigned position,
                              unsigned endPosition) noexcept {
    if (position >= endPosition) return curve.back();
    const auto segment = position / 32;
    const auto first = int{curve[segment]};
    const auto last = int{curve[segment + 1]};
    return static_cast<unsigned>(first + (last - first) * static_cast<int>(position % 32) / 32);
}

void Controller::appendHallMix(bool startup) {
    const auto position = hallPosition(hallMix);
    const auto opcode = startup ? 0x0c : 0x0b;
    for (const auto& route : hallMixRoutes)
        appendHallGain(route.processor, opcode, route.slot, route.format,
                       interpolateHallCurve(hallMixCurves[route.curve], position, 255));
}

void Controller::appendHallShape(bool startup) {
    const auto position = hallPosition(hallShape);
    const auto opcode = startup ? 0x0c : 0x0b;
    for (const auto& route : hallShapeRoutes)
        appendHallGain(route.processor, opcode, route.slot, route.format,
                       interpolateHallCurve(hallShapeCurves[route.curve], position, 254));
}

void Controller::appendHallEcho(unsigned parameter, bool startup) {
    const auto line = (parameter - hallFirstEcho) / 2;
    const auto& echo = hallEchoes[line];
    const auto position = hallPosition(parameter);
    if (parameter % 2 == 0) {
        appendHallGain(echo.processor, startup ? 0x0a : 0x09, echo.slot, echo.format,
                       unsigned{hallEchoLevels[position]} << 8);
    } else {
        const unsigned samples = 96 * position;
        const auto high = static_cast<std::uint8_t>(samples >> 8);
        const auto low = static_cast<std::uint8_t>(samples);
        const auto baseHigh = static_cast<std::uint8_t>(echo.base >> 8);
        const auto baseLow = static_cast<std::uint8_t>(echo.base);
        if (startup) appendZ80(echo.processor, 0x37, {echo.slot, baseHigh, baseLow, high, low});
        else appendZ80(echo.processor, 0x38, {echo.slot, baseHigh, baseLow, high, low, echo.fade});
    }
}

void Controller::appendHallFilter(unsigned parameter, bool startup) {
    const auto offset = 2 * (parameter - hallFirstFilter);
    const auto gain = static_cast<std::uint8_t>(4 * std::max(1u, hallPosition(parameter)));
    for (unsigned index = offset; index < offset + 2; ++index) {
        const auto& filter = hallFilters[index];
        appendZ80(filter.processor, startup ? 0x1c : 0x1b,
                  {filter.slot, filter.format, 0, 0, gain, 0, filter.pair, filter.fade}, 2);
    }
}

void Controller::appendHallDiffusion(bool startup) {
    const auto position = hallPosition(hallDiffusion) * 256 / 100;
    for (const auto& route : std::span(hallDiffusionRoutes).first(hallDiffusionCount)) {
        const auto& filter = route.filter;
        const auto gain = std::min(position * route.scale, unsigned{route.limit} << 6) << 2;
        appendZ80(filter.processor, startup ? 0x1e : 0x1d,
                  {filter.slot, filter.format, 0, 0, static_cast<std::uint8_t>(gain >> 8),
                   static_cast<std::uint8_t>(gain), filter.pair, filter.fade}, 2);
    }
}

unsigned Controller::hallSizeScale() const noexcept { return 16 + 9 * hallPosition(hallSize) / 2; }

unsigned Controller::hallFeedbackTime() const noexcept {
    const unsigned millis = hallReverbTimes[hallPosition(hallRtMid)];
    return hallPosition(hallDecayOptimization) < 10 ? millis / 10 : millis;
}

double Controller::hallMidCoefficient() const noexcept {
    const unsigned numerator = hallPosition(hallDecayOptimization) < 10 ? 53 : hallSizeScale() * 159 / 48;
    return std::pow(10.0, -static_cast<double>(numerator) / hallFeedbackTime());
}

void Controller::appendHallMid(bool startup) {
    const auto gain = static_cast<unsigned>(hallMidCoefficient() * 65535);
    for (const auto& route : hallMidRoutes)
        appendHallGain(route.processor, startup ? 0x0c : 0x0b, route.slot, route.format, gain);
}

void Controller::appendHallBass(bool startup) {
    const unsigned numerator = hallPosition(hallDecayOptimization) < 10 ? 53 : hallSizeScale() * 159 / 48;
    const auto bassTime = hallFeedbackTime() * hallBassFactors[hallPosition(hallBassMultiply)] / 10;
    const auto coefficient = hallMidCoefficient();
    auto middle = static_cast<float>(coefficient);
    // The ROM conversion to single precision discards the low mantissa bits.
    if (static_cast<double>(middle) > coefficient) middle = std::nextafter(middle, 0.0f);
    const double midGain = middle;
    const double correction = std::pow(10.0, -3.0 * numerator / bassTime) / (midGain * midGain) - midGain;
    const auto gain = static_cast<unsigned>(std::min(65535.0, std::abs(correction) * 65535));
    for (const auto& route : hallBassRoutes) {
        const auto format = static_cast<std::uint8_t>(route.format | (correction < 0 ? 0x20 : 0));
        appendHallGain(route.processor, startup ? 0x0a : 0x09, route.slot, format, gain);
    }
}

void Controller::appendHallDecay(bool startup, bool configureTaps) {
    if (configureTaps)
        for (const auto& tap : hallDecayTaps) appendZ80(tap.processor, 0x28, tap.data);
    const auto position = hallPosition(hallDecayOptimization);
    const auto index = position % 10;
    const auto size = hallSizeScale();
    const auto glide = std::max(1u, 8 * size / 80);
    const auto third = glide / 3;
    const auto mode = static_cast<std::uint8_t>(index == 0 ? 0 : (10 - index) * (3 * glide - third) / 10 + third);
    const auto rt = hallPosition(hallRtMid);
    const unsigned time = hallReverbTimes[rt];
    const auto tenths = (position < 10 ? time * size / 160 : time) / 100;
    for (unsigned processor = 0; processor < slaves.size(); ++processor)
        appendZ80(processor, startup ? 0x29 : 0x2a, {mode, static_cast<std::uint8_t>(tenths >> 8),
                  static_cast<std::uint8_t>(tenths), static_cast<std::uint8_t>(rt * 4)});
}

void Controller::appendStandby(unsigned firstProcessor) {
    for (unsigned processor : {firstProcessor, 1u - firstProcessor}) {
        appendZ80(processor, 0x1f, {});
        appendZ80(processor, 0x1a, {});
    }
}

void Controller::appendHallSetup() {
    for (unsigned processor = 0; processor < slaves.size(); ++processor)
        appendZ80(processor, 0x01, {hallWcsRotation});
    appendZ80(0, 0x10, {0x00, 0x1c}, 2);
    appendZ80(1, 0x10, {0x02, 0x1d}, 2);
    appendZ80(0, 0x10, {0x4c, 0x18}, 2);
    appendZ80(1, 0x10, {0x4e, 0x19}, 2);
    const std::uint8_t wetLeft = nativeFamily == ControlFamily::RoomPlate ? 0x3a : 0x3e;
    const std::uint8_t wetRight = nativeFamily == ControlFamily::RoomPlate ? 0x38 : 0x3c;
    appendZ80(0, 0x10, {hallMidRoutes[0].slot, 0x11}, 2);
    appendZ80(0, 0x10, {wetLeft, 0x11}, 2);
    appendZ80(1, 0x10, {hallMidRoutes[3].slot, 0x10}, 2);
    appendZ80(1, 0x10, {wetRight, 0x10}, 2);
    const auto size = hallSizeScale();
    const auto secondaryScale = 2 * size - 16;
    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        appendZ80(processor, 0x36, {static_cast<std::uint8_t>(size >> 8), static_cast<std::uint8_t>(size),
                  static_cast<std::uint8_t>(secondaryScale >> 8), static_cast<std::uint8_t>(secondaryScale)}, 2);
    }
    appendHallMix(true);
    appendHallMid(true);
    appendHallBass(true);
    appendHallTapAddresses(true);
    appendHallShape(true);
    for (unsigned parameter = hallFirstEcho; parameter < hallFirstFilter; ++parameter)
        appendHallEcho(parameter, true);
    for (unsigned parameter = hallFirstFilter; parameter < hallDiffusion; ++parameter)
        appendHallFilter(parameter, true);
    appendHallDiffusion(true);
    appendHallDecay(true, true);
    for (unsigned processor = 0; processor < slaves.size(); ++processor)
        appendZ80(processor, 0x04, {});
}

void Controller::loadHallCommandData(unsigned processor, std::uint8_t opcode) {
    auto& cpu = slaves[processor].cpu;
    switch (opcode) {
    case 0x1a: cpu.putBytes(0x1b00, hallStandby); break;
    case 0x01: cpu.putBytes(mailbox + 2, hallPrograms[processor]); break;
    case 0x36:
        if (nativeFamily != ControlFamily::Ambience) cpu.putBytes(mailbox + 6, hallSizeRoutes[processor]);
        break;
    default: break;
    }
}

void Controller::loadLargeHall(const rom::Images& images) {
    if (faderWords != hallWordLimits.size())
        throw std::runtime_error("Invalid Large Hall V4.10 factory record");
    const bool roomPlate = nativeFamily == ControlFamily::RoomPlate;
    const unsigned offset = roomPlate ? 0x15ea : 0;
    loadHallControls(images, offset);
    const auto hostRom = std::span(images.host);
    const auto romData = [hostRom](unsigned address, unsigned size) {
        return hostRom.subspan(address - rom::base, size);
    };
    const auto copy = [&](unsigned address, auto& data) {
        std::copy_n(romData(address, data.size()).begin(), data.size(), data.begin());
    };
    copy(0x08b336, hallStandby);
    copy(roomPlate ? 0x09c286 : 0x09abcc, hallPrograms[0]);
    copy(roomPlate ? 0x09c470 : 0x09adb6, hallPrograms[1]);
    copy(0x09b420 + offset, hallSizeRoutes[0]);
    copy(0x09b42c + offset, hallSizeRoutes[1]);
    appendStandby(1);
    appendHallSetup();
    loadHallFirmware(images);
    activeHallSize = hallPosition(hallSize);
    peakSubscribers = 3;
}

void Controller::loadHallFirmware(const rom::Images& images) {
#ifndef LEX480_HALL_RESET_PROBE
    throw std::runtime_error("Hall firmware requires support for clocked HSP reset");
#endif
    const auto hostRom = std::span(images.host);
    const auto romData = [hostRom](unsigned address, unsigned size) {
        return hostRom.subspan(address - rom::base, size);
    };
    for (unsigned processor : {1u, 0u}) {
        slaves[processor].cpu.resetZ80(images.z80);
        settleZ80(processor);
    }
    const auto idlePass = [&](unsigned processor) {
        advanceSlave<true>(processor, slaves[processor].tick + 1);
        settleZ80(processor);
    };
    for (unsigned index = 0; index < nativeCommandCount && !fault; ++index) {
        const auto& command = nativeCommands[index];
        auto& cpu = slaves[command.processor].cpu;
        if (command.opcode == 0x01) {
            cpu.putBytes(0x1b00, romData(0x08a82a, 512));
            if (nativeFamily == ControlFamily::RandomHall || nativeFamily == ControlFamily::Ambience)
                cpu.putBytes(0x1300, romData(0x0713e0, 1408));
            if (nativeFamily != ControlFamily::Ambience) cpu.putBytes(0x0b00, romData(0x08aa2e, 1024));
            cpu.jump(0);
            cpu.setReg(cpu.registerIndex("I"), 0);
            cpu.setReg(cpu.registerIndex("R"), 0);
            cpu.interruptibleAt = INT64_MAX;
            settleZ80(command.processor);
        }
        loadHallCommandData(command.processor, command.opcode);
        sendZ80(command.processor, command.opcode, std::span(command.data).first(command.size), command.firstByte);
        settleZ80(command.processor);
        idlePass(command.processor);
    }
    nativeCommandCount = 0;
    // The factory reference starts after the original main-loop warmup.
    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        for (unsigned pass = 0; pass < 128 && !fault; ++pass) idlePass(processor);
        auto& slave = slaves[processor];
        if (slave.cpu.value(0x4001, 1) != 1) fail("Large Hall Z80 did not enable I/O", processor);
        slave.active = slave.requestedPage = slave.cpu.value(0x4000, 1) & 1;
        slave.tick = slave.irqComplete = 0;
        slave.seenPeak.fill(-1);
    }
    dabFeedback = true;
#ifdef LEX480_HALL_RESET_PROBE
    prepareNativeHallReset(romData(0x08a82a, 512));
#endif
}

void Controller::appendHallRestart() {
    const auto size = hallPosition(hallSize);
    if (size == activeHallSize) return;
    activeHallSize = size;
    peakSubscribers = 0;
    appendStandby(0);
    appendHallReset();
    appendHallSetup();
}

void Controller::appendHallReset() {
    if (nativeCommandCount == nativeCommands.size()) {
        fail("Native Z80 command buffer exceeded");
        return;
    }
    auto& reset = nativeCommands[nativeCommandCount++];
    reset = {};
    reset.action = Z80Command::Action::ResetHall;
#ifdef LEX480_SMOOTH_PARAMETER_STEPS
    parameterSmoothing.beginReset(cursor / words);
#endif
}

void Controller::serviceSlavePeaks() {
    constexpr unsigned target = 0x1ef0;
    const std::array<std::uint8_t, 4> bytes{
        static_cast<std::uint8_t>(peak[0]), static_cast<std::uint8_t>(peak[1]), 0, 0};
    const auto packed = (std::uint32_t{peak[0]} << 24) | (std::uint32_t{peak[1]} << 16);
    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        // The first DMA store sets the ROM handler's zero flag. A silent
        // word reaches slot 0 only, even when that slot is unsubscribed.
        if (processor == 1 && packed == 0) break;
        if (!(peakSubscribers & (1u << processor))) continue;
        auto& slave = slaves[processor];
        slave.cpu.putBytes(target, bytes);
        emit(slave.tick, processor, PeakDma, 0x673a4, target, packed, 4);
    }
}

unsigned Controller::hallPosition(unsigned parameter) const noexcept {
    const auto offset = 16 + 2 * parameter;
    const auto raw = static_cast<std::int16_t>(unsigned{record[offset]} * 256 + record[offset + 1]);
    return static_cast<unsigned>(std::clamp<int>(raw, 0, hallWordLimits[parameter]));
}

void Controller::appendHallTapAddresses(bool startup) {
    auto spread = hallPosition(hallSpread);
    const auto size = hallSizeScale();
    if (hallPosition(hallDecayOptimization) < 10) spread = spread * size / 160;
    const auto delaySamples = 96 * hallPosition(hallPreDelay);
    const std::uint8_t opcode = startup ? 0x08 : 0x07;
    const std::uint8_t length = startup ? 3 : 4;
    for (const auto& tap : hallTaps) {
        const auto spreadSamples = tap.spread * (spread + hallSpreadBias) / (256 + hallSpreadBias);
        const auto samples = std::min(0x10000u, tap.base + delaySamples + spreadSamples);
        const auto address = 0xffffu - (samples & 0xffffu);
        const std::array<std::uint8_t, 4> payload{
            tap.slot, static_cast<std::uint8_t>(address >> 8), static_cast<std::uint8_t>(address), 5};
        appendZ80(tap.processor, opcode, std::span(payload).first(length));
    }
}

bool Controller::editLargeHall() {
    if (!usesHallControl()) return false;
    const auto parameter = current.parameter;
    switch (parameter) {
    case hallSize: appendHallRestart(); break;
    case hallMix: appendHallMix(false); break;
    case hallRtMid:
        appendHallMid(false);
        appendHallBass(false);
        appendHallDecay(false, false);
        break;
    case hallBassMultiply: appendHallBass(false); break;
    case hallShape: appendHallShape(false); break;
    case hallPreDelay: case hallSpread: appendHallTapAddresses(false); break;
    case hallDiffusion: appendHallDiffusion(false); break;
    case hallDecayOptimization:
        appendHallDecay(false, false);
        appendHallMid(false);
        appendHallBass(false);
        appendHallTapAddresses(false);
        break;
    default:
        if (parameter >= hallFirstEcho && parameter < hallFirstFilter) appendHallEcho(parameter, false);
        else if (parameter >= hallFirstFilter && parameter < hallDiffusion) appendHallFilter(parameter, false);
        else return false;
    }
    emit(cursor, -1, ParameterStart, 0, current.parameter, current.value, 2);
    advanceNativeEdit();
    return true;
}
