#ifdef LEX480_SMOOTH_DELAY_ADDRESSES
constexpr unsigned randomHallDecayOptimization = 19;
#endif

unsigned Controller::randomHallSize() const noexcept {
    const auto raw = static_cast<std::int16_t>(unsigned{record[16]} * 256 + record[17]);
    return static_cast<unsigned>(std::clamp<int>(raw, 0, 38));
}

void Controller::appendRandomHallRouting() {
    for (unsigned processor = 0; processor < slaves.size(); ++processor)
        appendZ80(processor, 0x01, {hallWcsRotation});
    appendZ80(0, 0x10, {0x00, 0x1c}, 2);
    appendZ80(1, 0x10, {0x02, 0x1d}, 2);
    appendZ80(0, 0x10, {0x4c, 0x18}, 2);
    appendZ80(1, 0x10, {0x4e, 0x19}, 2);
    appendZ80(0, 0x10, {0x0a, 0x11}, 2);
    appendZ80(0, 0x10, {0x42, 0x11}, 2);
    appendZ80(1, 0x10, {0x08, 0x10}, 2);
    appendZ80(1, 0x10, {0x40, 0x10}, 2);
    const auto primary = 4 * (randomHallSize() + 1);
    const auto secondary = static_cast<std::uint16_t>(2 * primary - 16u);
    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        appendZ80(processor, 0x36, {static_cast<std::uint8_t>(primary >> 8), static_cast<std::uint8_t>(primary),
                  static_cast<std::uint8_t>(secondary >> 8), static_cast<std::uint8_t>(secondary)}, 2);
    }
}

RandomHallControls::Words Controller::randomHallWords() const noexcept {
    RandomHallControls::Words words{};
    for (unsigned index = 0; index < words.size(); ++index) {
        const auto offset = 16 + 2 * index;
        words[index] = unsigned{record[offset]} * 256 + record[offset + 1];
    }
    return words;
}

void Controller::appendRandomHallSetup() {
    appendRandomHallRouting();
    const auto words = randomHallWords();
    const auto append = [this](unsigned processor, std::uint8_t command, unsigned first,
                               std::initializer_list<std::uint8_t> data) {
        appendZ80(processor, command, data, first);
    };
    for (unsigned parameter = 1; parameter < words.size(); ++parameter)
        randomHall->append(parameter, words, true, append);
    for (unsigned processor = 0; processor < slaves.size(); ++processor)
        appendZ80(processor, 0x04, {});
}

bool Controller::editRandomHall() {
    if (nativeFamily != ControlFamily::RandomHall) return false;
    emit(cursor, -1, ParameterStart, 0, current.parameter, current.value, 2);
    const auto parameter = current.parameter;
    const auto words = randomHallWords();
    const auto append = [this](unsigned processor, std::uint8_t command, unsigned first,
                               std::initializer_list<std::uint8_t> data) {
        appendZ80(processor, command, data, static_cast<std::uint8_t>(first));
    };
    const bool infinite = freezeWord(2, 64) == 64;
    if (parameter == hallSize) {
        const auto size = randomHallSize();
        if (size != activeHallSize) {
            activeHallSize = size;
            nativeFreeze.alive = false;
            nativeFreeze.phase = NativeFreeze::Phase::Finite;
            nativeFreeze.filterLevel = freezeWord(15, 63);
            nativeFreeze.inputLevel = nativeFreeze.inputTarget = freezeWord(22, 254);
            appendStandby(0);
            appendHallReset();
            appendRandomHallSetup();
        }
    } else if (parameter == 2 && infinite) {
        enterNativeFreeze();
        randomHall->appendMid(0x10000, false, append);
        randomHall->append(3, words, false, append);
    } else {
        if (parameter == 2) leaveNativeFreeze();
        if (parameter == 15 && !infinite) nativeFreeze.filterLevel = freezeWord(15, 63);
        randomHall->append(parameter, words, false, append);
    }
    advanceNativeEdit();
    return true;
}

void Controller::loadRandomHall(const rom::Images& images) {
    if (faderWords != RandomHallControls::Words{}.size())
        throw std::runtime_error("Invalid Random Hall factory record");
    randomHall.emplace(images.host);
    loadFreezeRoutes(images);
    nativeFreeze.filterLevel = freezeWord(15, 63);
    nativeFreeze.inputLevel = nativeFreeze.inputTarget = freezeWord(22, 254);
    const auto hostRom = std::span(images.host);
    const auto copy = [&](unsigned source, auto& data) {
        std::copy_n(hostRom.begin() + source - rom::base, data.size(), data.begin());
    };
    copy(0x08b336, hallStandby);
    copy(0x0a4574, hallPrograms[0]);
    copy(0x0a4762, hallPrograms[1]);
    copy(0x0a4dd0, hallSizeRoutes[0]);
    copy(0x0a4ddc, hallSizeRoutes[1]);
    appendStandby(1);
    appendRandomHallSetup();
    loadHallFirmware(images);
    activeHallSize = randomHallSize();
}
