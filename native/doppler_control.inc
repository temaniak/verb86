constexpr std::array<int, 6> dopplerWordLimits{86, 99, 253, 255, 1, 14};

unsigned Controller::dopplerPosition(unsigned parameter) const noexcept {
    const auto offset = 16 + 2 * parameter;
    const auto word = static_cast<std::int16_t>(unsigned{record[offset]} * 256 + record[offset + 1]);
    return static_cast<unsigned>(std::clamp<int>(word, 0, dopplerWordLimits[parameter]));
}

void Controller::appendDopplerPlay() {
    if (dopplerNeedsSetup) {
        const auto speed = std::max(1u, dopplerPosition(0));
        const auto maximumTime = (0x0da700u / speed - 0x0da7u) / 256u;
        const auto time = 19 * std::min(2 * dopplerPosition(1) + 4, maximumTime);
        const auto distance = static_cast<std::uint8_t>(dopplerPosition(2) + 2);
        const auto quality = static_cast<std::uint8_t>(dopplerPosition(3));
        const auto motion = static_cast<std::uint8_t>(dopplerPosition(4));
        const auto trigger = dopplerTriggers[dopplerPosition(5)];
        for (unsigned processor = 0; processor < slaves.size(); ++processor) {
            appendZ80(processor, 0x29, {1, distance, static_cast<std::uint8_t>(speed),
                      static_cast<std::uint8_t>(time >> 8), static_cast<std::uint8_t>(time), quality, motion, trigger});
        }
        dopplerNeedsSetup = false;
    }
    for (unsigned processor = 0; processor < slaves.size(); ++processor) appendZ80(processor, 0x2a, {1});
}

bool Controller::editDoppler() {
    if (nativeFamily != ControlFamily::Doppler) return false;
    if (current.parameter == lex480LarcActionEdit) appendDopplerPlay();
    else dopplerNeedsSetup = true;
    emit(cursor, -1, ParameterStart, 0, current.parameter, current.value, 2);
    advanceNativeEdit();
    return true;
}

void Controller::loadDoppler(const rom::Images& images) {
    if (faderWords != dopplerWordLimits.size()) throw std::runtime_error("Invalid Doppler factory record");
    std::copy_n(images.host.begin() + (0x0a7620 - rom::base), dopplerTriggers.size(), dopplerTriggers.begin());
    appendStandby(1);
    for (unsigned processor = 0; processor < slaves.size(); ++processor) appendZ80(processor, 0x01, {42});
    appendZ80(0, 0x10, {0, 0x1c}, 2);
    appendZ80(1, 0x10, {2, 0x1d}, 2);
    appendZ80(1, 0x10, {0x4c, 0x18}, 2);
    appendZ80(1, 0x10, {0x4e, 0x19}, 2);
    appendZ80(1, 0x10, {0x4a, 0x10}, 2);
    appendZ80(0, 0x28, {0xff, 0x1c}, 2);
    appendZ80(1, 0x28, {0x49, 0x10}, 2);
    for (unsigned processor = 0; processor < slaves.size(); ++processor) appendZ80(processor, 0x04, {});
    loadZ80Program(images, {{{0x06ad14, 2048}, {0x06b518, 2816}}}, {0x09cdb0, 0x09cf96});
}
