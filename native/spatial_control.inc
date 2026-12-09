// V4.10 routing, spatial controls and the noise-generator level.
constexpr std::array<unsigned, 6> panoramaLimits{255, 254, 254, 254, 254, 23};
constexpr std::array<unsigned, 25> binauralLimits{
    106, 106, 106,
    1200, 26, 1200, 26, 1200, 26, 1200, 26, 1200, 26, 1200, 26,
    39, 39, 63, 99, 63, 63, 1, 106, 39, 63
};

struct SpatialEchoRoute {
    std::uint8_t processor, slot;
};

constexpr std::array<SpatialEchoRoute, 6> binauralEchoes{{
    {0, 0x1f}, {1, 0x21}, {1, 0x1d}, {0, 0x1b}, {0, 0x21}, {1, 0x23}
}};

constexpr std::array<std::uint8_t, 4> panoramaMixSlots{0x3c, 0x3a, 0x40, 0x3e};
struct PanoramaTap {
    std::uint8_t slot, format;
    std::uint16_t base;
};

constexpr std::array<PanoramaTap, 6> panoramaTaps{{
    {0x16, 0x22, 0xfffa}, {0x18, 0x02, 0xfe6e}, {0x1f, 0x02, 0xfece},
    {0x2a, 0x22, 0xff32}, {0x2c, 0x02, 0xfe0a}, {0x33, 0x02, 0xff96},
}};

void Controller::appendSpatialControl(unsigned parameter, bool startup) {
    const auto offset = 16 + 2 * parameter;
    const auto word = std::int16_t(unsigned{record[offset]} << 8 | record[offset + 1]);
    const auto limit = nativeFamily == ControlFamily::PinkNoise ? 26 :
        nativeFamily == ControlFamily::Panorama ? panoramaLimits[parameter] : binauralLimits[parameter];
    const auto position = static_cast<unsigned>(std::clamp<int>(word, 0, limit));
    const auto gain = [&](unsigned id, std::uint8_t slot, std::uint8_t format, unsigned value) {
        appendHallGain(id, startup ? 0x0a : 0x09, slot, format, value);
    };
    const auto tap = [&](unsigned id, std::uint8_t slot, unsigned address, std::uint8_t fade) {
        const auto high = static_cast<std::uint8_t>(address >> 8);
        const auto low = static_cast<std::uint8_t>(address);
        if (startup) appendZ80(id, 0x08, {slot, high, low});
        else appendZ80(id, 0x07, {slot, high, low, fade});
    };

    if (nativeFamily == ControlFamily::PinkNoise) {
        gain(0, 0x49, 0x02, unsigned{hallEchoLevels[position]} << 8);
    } else if (nativeFamily == ControlFamily::Panorama) {
        switch (parameter) {
        case 0:
            for (unsigned index = 0; index < panoramaMixSlots.size(); ++index) {
                const auto level = interpolateHallCurve(hallMixCurves[index % 2], position, 255);
                appendHallGain(0, startup ? 0x0c : 0x0b, panoramaMixSlots[index], 0x02, level);
            }
            break;
        case 1:
            for (const auto& route : panoramaTaps)
                gain(0, route.slot, route.format, position << 8);
            break;
        case 2:
            gain(0, 0x0c, 0x02, position << 8);
            gain(0, 0x10, 0x22, position << 8);
            break;
        case 3: case 4:
            gain(0, parameter == 3 ? 0 : 2, 0x02, position << 8);
            break;
        case 5:
            for (const auto& route : panoramaTaps)
                tap(0, route.slot, route.base - position, 2);
            break;
        }
    } else {
        const auto stereoGain = [&](std::uint8_t left, std::uint8_t right) {
            gain(0, left, 0x02, delayLevel(position));
            gain(1, right, 0x02, delayLevel(position));
        };
        const auto width = [&](std::uint8_t left, std::uint16_t base, std::uint8_t fade = 2) {
            tap(0, left, base - position, fade);
            tap(1, left + 2, base - position, fade);
        };
        const auto filter = [&](std::uint8_t left, std::uint8_t right) {
            const auto coefficient = static_cast<std::uint8_t>((position & ~3u) << 2);
            appendZ80(0, startup ? 0x1c : 0x1b,
                      {left, 1, 0, 0, coefficient, 0, static_cast<std::uint8_t>(left - 1), 1}, 2);
            appendZ80(1, startup ? 0x1c : 0x1b,
                      {right, 1, 0, 0, coefficient, 0, static_cast<std::uint8_t>(right - 1), 1}, 2);
        };

        if (parameter >= 3 && parameter <= 14) {
            const auto& route = binauralEchoes[(parameter - 3) / 2];
            if (parameter % 2) tap(route.processor, route.slot, 0xff9a - 4 * position, 2);
            else gain(route.processor, route.slot, 0x02, unsigned{hallEchoLevels[position]} << 8);
            return;
        }

        switch (parameter) {
        case 0: stereoGain(0x24, 0x25); break;
        case 1: stereoGain(0x2c, 0x2e); break;
        case 2: stereoGain(0x08, 0x0a); break;
        case 15: width(0x30, 0x159e); break;
        case 16: width(0x32, 0xb1de); break;
        case 17: filter(0x27, 0x28); break;
        case 18: {
            constexpr std::array<unsigned, 3> scales{56, 48, 40};
            const unsigned scaled = position * 256 / 100;
            for (unsigned processor = 0; processor < 2; ++processor) {
                for (unsigned stage = 0; stage < scales.size(); ++stage) {
                    const auto value = std::min(scaled * scales[stage] * 4, 0xc000u);
                    const auto slot = static_cast<std::uint8_t>(0x0d + 2 * processor + 4 * stage);
                    appendZ80(processor, startup ? 0x1e : 0x1d,
                              {slot, 0x42, 0, 0, static_cast<std::uint8_t>(value >> 8),
                               static_cast<std::uint8_t>(value), static_cast<std::uint8_t>(slot + 2), 0x22}, 2);
                }
            }
            break;
        }
        case 19: filter(0x2b, 0x2d); break;
        case 20: filter(0x2f, 0x31); break;
        case 21: width(0x19, 0xff9c, 1); break;
        case 22: stereoGain(0x00, 0x02); break;
        case 23: width(0x34, 0x0dce); break;
        case 24: filter(0x0c, 0x0e); break;
        }
    }
}

void Controller::runSpatialCommands(bool idlePass) {
    for (unsigned index = 0; index < nativeCommandCount && !fault; ++index) {
        const auto& command = nativeCommands[index];
        const auto id = command.processor;
        sendZ80(id, command.opcode, std::span(command.data).first(command.size), command.firstByte);
        settleZ80(id);
        if (idlePass && !fault) {
            advanceSlave<true>(id, slaves[id].tick + 1);
            settleZ80(id);
        }
    }
    nativeCommandCount = 0;
}

void Controller::loadSpatialControl(const rom::Images& images) {
    const bool binaural = nativeFamily == ControlFamily::Binaural;
    const bool panorama = nativeFamily == ControlFamily::Panorama;
    const bool pinkNoise = nativeFamily == ControlFamily::PinkNoise;
    const auto expected = binaural ? binauralLimits.size() : panorama ? panoramaLimits.size() : unsigned(pinkNoise);
    if (faderWords != expected) throw std::runtime_error("Invalid spatial V4.10 factory record");

    const auto hostRom = std::span(images.host);
    const auto upload = [&](unsigned id, unsigned destination, unsigned address, unsigned size) {
        slaves[id].cpu.putBytes(destination, hostRom.subspan(address - rom::base, size));
    };
    if (binaural || pinkNoise)
        std::copy_n(hostRom.begin() + 0x0a6cd0 - rom::base, hallEchoLevels.size(), hallEchoLevels.begin());
    if (binaural)
        std::copy_n(hostRom.begin() + 0x0a6cec - rom::base, delayLevelCurve.size(), delayLevelCurve.begin());
    if (panorama) {
        for (unsigned curve = 0; curve < hallMixCurves.size(); ++curve)
            for (unsigned point = 0; point < hallMixCurves[curve].size(); ++point)
                hallMixCurves[curve][point] = static_cast<std::uint16_t>(
                    readRomBigEndian(hostRom, 0x0a6c7c - 18 * curve + 2 * point, 2));
    }

    if (pinkNoise) {
        auto& cpu = slaves[0].cpu;
        // The generator changes the IM1 vector and the main-loop call.
        cpu.put(0x0038, 0x0b30c3, 3);
        cpu.bindZ80ImmediateWord(0x0038);
        cpu.addZ80Call(0x0026, 0x00f8);
    }
    for (unsigned id : {1u, 0u}) {
        slaves[id].cpu.resetZ80(images.z80);
        settleZ80(id);
        appendZ80(id, 0x1f, {});
        runSpatialCommands(!pinkNoise);
        upload(id, 0x1b00, 0x08b336, 256);
        appendZ80(id, 0x1a, {});
        runSpatialCommands(!pinkNoise);
    }

    if (pinkNoise) {
        upload(0, 0x0b00, 0x097dc6, 384);
        auto& cpu = slaves[0].cpu;
        cpu.jump(0);
        cpu.setReg(cpu.registerIndex("I"), 0);
        cpu.setReg(cpu.registerIndex("R"), 0);
        cpu.interruptibleAt = INT64_MAX;
        settleZ80(0);
        nativeXreg = 0x7fffff;
    }
    const auto loadWcs = [&](unsigned processor, unsigned address) {
        upload(processor, mailbox + 2, address, pageBytes);
        appendZ80(processor, 0x01, {42});
        runSpatialCommands(!pinkNoise);
    };
    loadWcs(0, binaural ? 0x0adde2 : panorama ? 0x0a40fa : pinkNoise ? 0x0b2c4e : 0x09a9a6);
    if (binaural) loadWcs(1, 0x0adfc4);

    const unsigned right = binaural ? 1 : 0;
    appendZ80(0, 0x10, {0x00, 0x1c}, 2);      // ADC L
    appendZ80(right, 0x10, {0x02, 0x1d}, 2);  // ADC R
    appendZ80(0, 0x10, {0x4c, 0x18}, 2);      // Main L
    appendZ80(right, 0x10, {0x4e, 0x19}, 2);  // Main R
    if (binaural) {
        appendZ80(0, 0x10, {0x28, 0x11}, 2);
        appendZ80(0, 0x10, {0x3e, 0x11}, 2);
        appendZ80(1, 0x10, {0x2a, 0x10}, 2);
        appendZ80(1, 0x10, {0x40, 0x10}, 2);
    }
    if (pinkNoise) appendZ80(0, 0x28, {0x4d}, 2);
    for (unsigned parameter = 0; parameter < faderWords; ++parameter)
        appendSpatialControl(parameter, true);
    appendZ80(0, 0x04, {});
    appendZ80(1, binaural ? 0x04 : 0x20, {});
    runSpatialCommands(!pinkNoise);

    for (unsigned id = 0; id < slaves.size(); ++id) {
        auto& slave = slaves[id];
        if (!pinkNoise) {
            for (unsigned pass = 0; pass < 128 && !fault; ++pass) {
                advanceSlave<true>(id, slave.tick + 1);
                settleZ80(id);
            }
        }
        slave.active = slave.requestedPage = slave.cpu.value(0x4000, 1) & 1;
        slave.tick = slave.irqComplete = 0;
        slave.seenPeak.fill(-1);
    }
    dabFeedback = true;
}

bool Controller::editSpatialControl() {
    if (!usesSpatialControl()) return false;
    emit(cursor, -1, ParameterStart, 0, current.parameter, current.value, 2);
    appendSpatialControl(current.parameter, false);
    advanceNativeEdit();
    return true;
}
