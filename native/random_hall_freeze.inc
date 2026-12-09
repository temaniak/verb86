void Controller::loadFreezeRoutes(const rom::Images& images) {
    const auto rom = std::span(images.host);
    const auto byte = [&](unsigned address) {
        return static_cast<std::uint8_t>(readRomBigEndian(rom, address, 1));
    };
    for (unsigned index = 0; index < nativeFreeze.filters.size(); ++index) {
        const auto address = 0x0a4ebe + 8 * index;
        nativeFreeze.filters[index] = {
            byte(address), byte(address + 1), byte(address + 2), byte(address + 5), byte(address + 6)};
    }
    const auto loadGain = [&](auto& routes, unsigned start) {
        for (unsigned index = 0; index < routes.size(); ++index) {
            const auto address = start + 4 * index;
            routes[index] = {byte(address), byte(address + 1), byte(address + 2), 0};
        }
    };
    loadGain(nativeFreeze.input, 0x0a4fa0);
    loadGain(nativeFreeze.output, 0x0a4fc2);
}

unsigned Controller::freezeWord(unsigned index, unsigned limit) const noexcept {
    const auto offset = 16 + 2 * index;
    const auto value = static_cast<std::int16_t>(unsigned{record[offset]} * 256 + record[offset + 1]);
    return static_cast<unsigned>(std::clamp<int>(value, 0, static_cast<int>(limit)));
}

void Controller::appendFreezeOutput(unsigned gain) {
    for (const auto& route : nativeFreeze.output)
        appendHallGain(route.processor, 0x09, route.slot, route.format, gain << 8);
}

void Controller::appendFreezeCommand(unsigned processor, std::uint8_t opcode,
                                     std::initializer_list<std::uint8_t> data, std::uint8_t first,
                                     Z80Command::Action action) {
    auto& task = nativeFreeze;
    if (task.count == task.commands.size() || data.size() > task.commands.front().data.size()) {
        fail("Random Hall freeze command buffer exceeded");
        return;
    }
    task.commands[task.count++] = {processor, opcode, first, static_cast<std::uint8_t>(data.size()), {}, action};
    std::copy(data.begin(), data.end(), task.commands[task.count - 1].data.begin());
}

void Controller::setFreezeGate(unsigned processor, std::uint8_t value) {
    slaves[processor].cpu.put(0x1321, value, 1);
    emit(cursor, processor, HostRam, 0, 0x1321, value, 1);
}

void Controller::armFreezeTask() {
    auto& task = nativeFreeze;
    task.next = task.count = 0;
    task.slave = -1;
    task.alive = true;
    task.resumeThawInput = task.finishAfterCommands = false;
    task.wake = irqNumber + 50;
}

void Controller::enterNativeFreeze() {
    auto& task = nativeFreeze;
    task.phase = NativeFreeze::Phase::Entering;
    task.alive = false;
    appendFreezeOutput(0);
    task.inputLevel = task.inputTarget;
    if (task.filterLevel == 256) {
        for (const auto& route : task.filters) {
            appendZ80(route.processor, 0x33, {route.slot, 0});
            nativeCommands[nativeCommandCount - 1].action = Z80Command::Action::WaitForFreezeFilter;
        }
    }
    task.filterLevel = 4 * freezeWord(15, 63);
    if (nativeCommandCount == nativeCommands.size()) {
        fail("Native Z80 command buffer exceeded");
        return;
    }
    auto& start = nativeCommands[nativeCommandCount++];
    start = {};
    start.action = Z80Command::Action::StartFreeze;
}

void Controller::leaveNativeFreeze() {
    auto& task = nativeFreeze;
    if (task.phase == NativeFreeze::Phase::Finite) return;
    if (task.phase == NativeFreeze::Phase::Complete) armFreezeTask();
    task.phase = NativeFreeze::Phase::Finite;
    for (unsigned processor = 0; processor < slaves.size(); ++processor) setFreezeGate(processor, 0);
    appendFreezeOutput(freezeWord(23, 254));
}

bool Controller::nativeFreezeRunnable() const {
    const auto& task = nativeFreeze;
    return task.alive && (task.slave >= 0 ? slaves[task.slave].interruptDone(cursor) : task.wake <= irqNumber);
}

void Controller::makeFreezeStep() {
    auto& task = nativeFreeze;
    using Phase = NativeFreeze::Phase;
    const auto gain = [&](unsigned value) {
        for (const auto& route : task.input)
            appendFreezeCommand(route.processor, 0x09,
                                {route.slot, route.format, 0, 0, static_cast<std::uint8_t>(value), 0}, 2);
    };
    const auto filter = [&] {
        const auto coefficient = static_cast<std::uint8_t>(16 * std::max(1u, task.filterLevel / 16));
        for (const auto& route : task.filters)
            appendFreezeCommand(route.processor, 0x1b,
                                {route.slot, route.format, 0, 0, coefficient, 0, route.pair, route.fade}, 2);
    };
    const auto changeTopology = [&](std::uint8_t enabled) {
        for (const auto& route : task.filters)
            appendFreezeCommand(route.processor, 0x33, {route.slot, enabled}, 1, Z80Command::Action::WaitForFreezeFilter);
        if (enabled)
            for (unsigned processor = 0; processor < slaves.size(); ++processor)
                appendFreezeCommand(processor, 0, {1}, 0, Z80Command::Action::FreezeGate);
    };
    const auto finish = [&] {
        task.phase = Phase::Complete;
        task.finishAfterCommands = true;
    };

    if (task.phase == Phase::Entering || task.phase == Phase::EnteringOneRampComplete) {
        if (task.inputLevel != 0) {
            gain(--task.inputLevel);
        } else if (task.phase == Phase::EnteringOneRampComplete) {
            finish();
            return;
        } else {
            task.phase = Phase::EnteringOneRampComplete;
        }
        if (task.filterLevel < 255) {
            task.filterLevel = std::min(255u, task.filterLevel + 16);
            filter();
        } else if (task.filterLevel == 255) {
            changeTopology(1);
            task.filterLevel = 256;
            if (task.phase == Phase::EnteringOneRampComplete) finish();
            else task.phase = Phase::EnteringOneRampComplete;
        }
        return;
    }

    if (task.resumeThawInput) {
        task.resumeThawInput = false;
    } else {
        const unsigned target = 4 * freezeWord(15, 63);
        if (task.filterLevel == 256) {
            changeTopology(0);
            task.filterLevel = 255;
            task.resumeThawInput = true;
            return;
        }
        if (task.filterLevel > target) {
            task.filterLevel = std::max(target, task.filterLevel - 8);
            filter();
        } else if (task.phase == Phase::LeavingOneRampComplete) {
            finish();
            return;
        } else {
            task.phase = Phase::LeavingOneRampComplete;
        }
    }
    // The setup routine latches this target. A live gain edit programs
    // the taps directly while the freeze task keeps the latched value.
    if (task.inputLevel < task.inputTarget) {
        task.inputLevel = std::min(task.inputTarget, task.inputLevel + 8) + 1;
        gain(task.inputLevel);
    } else if (task.phase == Phase::LeavingOneRampComplete) {
        finish();
    }
}

void Controller::runNativeFreeze() {
    auto& task = nativeFreeze;
    if (task.slave >= 0) task.slave = -1;
    if (task.next == task.count && task.count == 0) makeFreezeStep();
    while (task.next < task.count && !fault) {
        const auto& command = task.commands[task.next];
        if (command.action == Z80Command::Action::WaitForFreezeFilter &&
            slaves[command.processor].cpu.value(0x1f06, 1)) {
            task.wake = irqNumber + 1;
            return;
        }
        ++task.next;
        if (command.action == Z80Command::Action::FreezeGate) {
            setFreezeGate(command.processor, command.data[0]);
            continue;
        }
        sendZ80(command.processor, command.opcode, std::span(command.data).first(command.size), command.firstByte);
        task.slave = static_cast<int>(command.processor);
        return;
    }
    task.next = task.count = 0;
    task.alive = !task.finishAfterCommands;
    task.wake = irqNumber + 50;
}
