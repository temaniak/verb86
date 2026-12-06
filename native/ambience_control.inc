AmbienceControls::Words Controller::ambienceWords() const noexcept {
    AmbienceControls::Words values{};
    for (unsigned index = 0; index < values.size(); ++index) {
        const auto offset = 16 + 2 * index;
        values[index] = static_cast<std::uint16_t>(unsigned{record[offset]} * 256 + record[offset + 1]);
    }
    return values;
}

void Controller::appendAmbienceSetup(const AmbienceControls::Words& values) {
    ambienceControls->appendSetup(values,
        [&](unsigned processor, std::uint8_t command, unsigned first, std::span<const std::uint8_t> data) {
            appendZ80(processor, command, data, static_cast<std::uint8_t>(first));
        });
}

void Controller::loadAmbience(const rom::Images& images) {
    if (faderWords != AmbienceControls::Words{}.size())
        throw std::runtime_error("Invalid Ambience V4.10 factory record");
    const auto hostRom = std::span(images.host);
    ambienceControls.emplace(hostRom);
    const auto romData = [hostRom](unsigned address, unsigned size) {
        return hostRom.subspan(address - rom::base, size);
    };
    std::copy_n(romData(0x08b336, hallStandby.size()).begin(), hallStandby.size(), hallStandby.begin());
    std::copy_n(romData(0x0a6138, pageBytes).begin(), pageBytes, hallPrograms[0].begin());
    std::copy_n(romData(0x0a6322, pageBytes).begin(), pageBytes, hallPrograms[1].begin());

    appendStandby(1);
    const auto values = ambienceWords();
    appendAmbienceSetup(values);
    loadHallFirmware(images);
    activeAmbienceSize = AmbienceControls::position(values, AmbienceControls::size);
}

bool Controller::editAmbience() {
    if (nativeFamily != ControlFamily::Ambience) return false;
    const auto values = ambienceWords();
    emit(cursor, -1, ParameterStart, 0, current.parameter, current.value, 2);
    if (current.parameter == AmbienceControls::size) {
        const auto size = AmbienceControls::position(values, AmbienceControls::size);
        if (size != activeAmbienceSize) {
            activeAmbienceSize = size;
            appendStandby(0);
            appendHallReset();
            appendAmbienceSetup(values);
        }
    } else {
        ambienceControls->appendControl(current.parameter, values, false,
            [&](unsigned processor, std::uint8_t command, unsigned first, std::span<const std::uint8_t> data) {
                appendZ80(processor, command, data, static_cast<std::uint8_t>(first));
            });
    }
    advanceNativeEdit();
    return true;
}
