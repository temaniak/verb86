// The private bus fixture supplies phase inputs. Each committed port write,
// SRAM address and data byte must agree with the executing original 68008.
// Times ending in 96 are ticks of the common 96 MHz grid (12/host CLK, 25/ZCLK).
void Controller::loadResetProbe(const std::filesystem::path& prepared) {
    std::ifstream in(prepared/"reset-clock.txt");
    if (!in) return;
    auto& p = resetProbe;
    in >> p.grant;
    if (p.grant != 79 && p.grant != 92) throw std::runtime_error("Invalid reset probe grant window");
    ProbeWrite w{};
    while (in >> std::dec >> w.clocks >> std::hex >> w.pc >> w.address >> w.value >> std::dec >> w.width)
        p.writes.push_back(w);
    if (!in.eof() || p.writes.empty() || !dabFeedback) throw std::runtime_error("Incomplete reset fixture");
    const auto& host = *legacyHost;
    p.ipl = host.registerIndex("IPL");
    p.hostA2 = host.registerIndex("A2");
    p.hostA3 = host.registerIndex("A3");
    p.observeFetches = std::filesystem::exists(prepared/"capture-fetches");
    p.enabled = true;
}

void Controller::prepareNativeHallReset(std::span<const std::uint8_t> overlay) {
    auto& p = resetProbe;
    p.grant = 79;
    p.writes.reserve(584);
    const auto port = [&](std::uint64_t at, unsigned pc, unsigned address, unsigned value) {
        p.writes.push_back({at, pc, address, value, 1});
    };
    const auto word = [&](std::uint64_t at, unsigned pc, unsigned destination, unsigned index) {
        const auto value = unsigned{overlay[2 * index]} * 256 + overlay[2 * index + 1];
        p.writes.push_back({at, pc, destination + 2 * index, value, 2});
    };
    constexpr unsigned setBlock = 0x4000e, clearBlock = 0x4000f, control = 0xc0015;
    // Two 512-byte uploads, each using sixteen DUART block intervals.
    // Offsets are on the verified 8 MHz host bus grid.
    for (unsigned processor = 0; processor < slaves.size(); ++processor) {
        const auto start = 11396 + 22964 * processor;
        const auto reset = processor == 0 ? 0x0d : 0x07;
        const auto destination = slaveBus[processor] + 0x1b00;
        port(start, 0x893c4, control, reset);
        port(start + 2008, 0x8949e, setBlock, 0x10);
        port(start + 2016, 0x894a6, control, 0x0f);
        for (unsigned block = 0; block < 15; ++block) {
            const auto time = start + 2144 + 986 * block;
            for (unsigned index = 0; index < 16; ++index)
                word(time + 48 * index, 0x894c2, destination, 16 * block + index);
            port(time + 790, 0x894d6, clearBlock, 0x10);
            port(time + 914, 0x894ea, setBlock, 0x10);
        }
        const auto final = start + 2144 + 986 * 15 - 2;
        for (unsigned index = 0; index < 16; ++index)
            word(final + 46 * index, 0x894fc, destination, 240 + index);
        port(final + 790, 0x8950e, clearBlock, 0x10);
        port(final + 798, 0x89516, control, reset);
        port(final + 2606, 0x895bc, control, 0x0f);
    }
    p.native = p.enabled = true;
}

void Controller::beginNativeHallReset() {
    auto& p = resetProbe;
    if ((p.next != 0 && p.next != p.writes.size()) || !p.lastSlaveInt ||
        p.lastSlaveInt * 25 <= p.lastBeat96 || p.highBeat96 || p.block) {
        fail("Missing new Hall reset transaction");
        return;
    }
    p.next = 0;
    p.active = true;
    p.epoch96 = ((p.lastSlaveInt * 25 + 11) / 12) * 12;
}

void Controller::finishProbeInstruction(unsigned id, std::uint64_t start, unsigned pc, unsigned op, unsigned duration) {
    auto& pin = resetProbe.pins[id];
    if (!pin.requesting) return;
    const auto end96 = 25*(start+duration);
    if (pin.firstWindow) {
        if (pin.as96 >= end96) return;
        const bool atXor = op == 0xaf && duration == 4;
        const bool atWrite = op == 0x32 && duration == 13 && pin.as96 >= end96-75;
        if (pin.as96 < 25*start || pin.as96 >= end96-25 || !(atXor || atWrite)) {
            fault.set("Z80 BUSREQ", "first request outside the specified last machine cycle", pc, op);
            return;
        }
    } else {
        // Only the first HSP0 request is varied. For later blocks the fixture
        // issues AS two T before the next eligible instruction boundary,
        // inside its final machine cycle. This is a selected bench stimulus.
        const auto eligible = (end96-50)/12*12;
        if (eligible < pin.as96 || pin.pcclr) return;
        pin.as96 = eligible;
    }
    unsigned address = resetProbe.writes[resetProbe.next].address;
    emit(pin.as96/25, id, ProbeAs, resetProbe.writes[resetProbe.next].pc, address, 0, pin.as96%25);
    pin.ack96 = end96;
    emit(end96/25, id, ProbeBusack, slaves[id].cpu.pc(), address, 0, 0);
    pin.ack = true;
    pin.requesting = false;
    pin.firstWindow = false;
}

Controller::ProbeStep Controller::stepResetProbe() {
    auto* host = legacyHost ? &*legacyHost : nullptr;
    auto& p = resetProbe;
    if (p.native && p.timerPending && !p.masked) return ProbeStep::Wait;
    const unsigned pc = p.native ? p.writes[p.next].pc : host->pc();
    if (!p.active) {
        if (pc != 0x893c4) return ProbeStep::Ordinary;
        if ((p.next != 0 && p.next != p.writes.size()) || !p.lastSlaveInt ||
            p.lastSlaveInt*25 <= p.lastBeat96 || p.highBeat96 || p.block) {
            fail("Missing new scheduled reset transaction", pc);
            return ProbeStep::Wait;
        }
        // A later Size edit uses the same upload protocol. Every new CPU port
        // and data write is still checked against the captured transaction.
        p.next = 0;
        p.active = true;
        p.epoch96 = ((p.lastSlaveInt*25+11)/12)*12;
    }
    if (pc == 0x893e0 || pc == 0x89534) {
        host->step(); // The original upload/release driver executes in the reference fixture.
        return ProbeStep::Retired;
    }
    if (pc != 0x893c4 && pc != 0x894a6 && pc != 0x89516 && pc != 0x895bc &&
        pc != 0x8949e && pc != 0x894d6 && pc != 0x894ea && pc != 0x8950e &&
        pc != 0x894c2 && pc != 0x894fc) return ProbeStep::Ordinary;
    if (p.next >= p.writes.size() || p.writes[p.next].pc != pc) {
        fault.set("68008 PC", "original reset bus path differs from scheduled trace", pc, p.next);
        return ProbeStep::Wait;
    }
    const auto& w = p.writes[p.next];
    auto due = p.epoch96 + 12*w.clocks;
    const auto now = cursor*25;
    if (w.width == 2) {
        const unsigned id = w.address >= slaveBus[1] ? 1 : 0;
        auto& pin = p.pins[id];
        auto& z80 = slaves[id].cpu;
        const auto offset = w.address-slaveBus[id];
        const auto address = p.native ? w.address : host->reg(hostA0);
        const auto data = p.native ? w.value : host->value(host->reg(p.hostA2), 2);
        if (!p.block || pin.reset || offset+2 > 0x2000 || address != w.address || data != w.value) {
            fault.set("68008 DMA", "invalid original word or pin state", pc, address);
            return ProbeStep::Wait;
        }
        if (!pin.ack) {
            if (!pin.requesting) {
                pin.requesting = true;
                pin.as96 = pin.firstWindow ? ((25*pin.start+11)/12)*12 +
                    12*(id == 0 && p.grant == 92 ? 188 : 160) : due;
            }
            return ProbeStep::Wait;
        }
        // Acknowledge precedes DTACK. Separate the two byte transfers on the
        // host's 8 MHz grid. Four CLK per beat is the fixture's no-wait case.
        const auto first = ((std::max({due,pin.ack96,p.lastBeat96})+11)/12)*12 + 48;
        if (!p.highBeat96) {
            if (now < first) return ProbeStep::Wait;
            z80.put(offset, data>>8, 1);
            emit(first/25, id, ProbeDma, pc, address, data>>8, first%25);
            p.highBeat96 = first;
        }
        const auto second = p.highBeat96+48;
        if (now < second) return ProbeStep::Wait;
        if (host) {
            host->step();
            if (host->value(address,2) != data) { fail("Guest DMA store did not retire", pc); return ProbeStep::Wait; }
        }
        z80.put(offset+1, data&255, 1);
        emit(second/25, id, ProbeDma, pc, address+1, data&255, second%25);
        p.highBeat96 = 0;
        p.lastBeat96 = second;
    } else {
        due = std::max(due,p.lastBeat96+12);
        if (now < due) return ProbeStep::Wait;
        const auto old = host ? host->value(w.address, 1) : p.pctl;
        auto address = w.address;
        auto value = w.value;
        if (host) {
            if (pc == 0x893c4 || pc == 0x895bc) address = host->reg(hostA0);
            else if (pc == 0x894a6 || pc == 0x89516) address = host->reg(p.hostA3);
            else address = (pc == 0x8949e || pc == 0x894ea) ? 0x4000e : 0x4000f;
            if (address != w.address) { fail("Guest port differs from reset trace", address); return ProbeStep::Wait; }
            host->step();
            value = host->value(address, 1);
            if (value != w.value) { fail("Guest port data differs from reset trace", pc); return ProbeStep::Wait; }
        }
        if (address == 0xc0015) {
            if (p.native) {
                p.pctl = value;
                if (pc == 0x893c4) p.masked = true;
                if (pc == 0x894a6) p.loaderGuard = true;
                if (pc == 0x89516) p.loaderGuard = p.masked = false;
            }
            emit(due/25, -1, ProbePctl, pc, address, value, due%25);
            for (unsigned id = 0; id < 2; ++id) {
                const auto mask = host ? host->value(0xa882a + id, 1) : 2u << (id * 2);
                if (!((old^value)&mask)) continue;
                auto& pin = p.pins[id];
                auto& slave = slaves[id];
                pin.reset = !(value&mask);
                if (pin.reset) {
                    if (pin.lastPeripheral*25 > due) {
                        fault.set("PCTL", "in-flight peripheral write crosses reset", pc, id); return ProbeStep::Wait;
                    }
                    if (pin.ack || pin.requesting) { fail("Reset before bus release", pc); return ProbeStep::Wait; }
#ifdef LEX480_HALL_SIZE_CONTROL
                    if (pc == 0x893c4 && editing && current.parameter == 0)
                        lex480_hsp_discard_sweep_input(hsp.get(), id);
#endif
                    slave.cpu.jump(0);
                    slave.cpu.setReg(slave.cpu.registerIndex("I"),0);
                    slave.cpu.setReg(slave.cpu.registerIndex("R"),0);
                    slave.cpu.interruptibleAt = INT64_MAX;
                    slave.irqPending = slave.waitingDab = false;
                    slave.irqReturn = -1;
                    // WAITEN is on the board and clears at PCCLR, independently of this CPU reset.
                } else {
                    pin.start = (due+24)/25;
                    slave.tick = std::max(pin.start,pin.pcclr);
                    pin.firstWindow = pc == 0x894a6;
                    emit(slave.tick, id, ProbeStart, slave.cpu.pc(), address, value, 0);
                }
            }
        } else {
            p.block = address == 0x4000e;
            if (p.native && p.block) p.masked = true;
            if (p.native && pc == 0x894d6 && p.timerPending) p.masked = false;
            emit(due/25, -1, ProbeBlock, pc, address, p.block, due%25);
            if (!p.block) for (unsigned id=0; id<2; ++id) {
                auto& pin = p.pins[id];
                if (pin.ack) {
                    emit(due/25, id, ProbeBusRelease, pc, address, 1, due%25);
                    pin.ack = false;
                    slaves[id].tick = (due+24)/25;
                }
            }
        }
        p.lastBeat96 = due;
    }
    ++p.next;
    if (p.next == p.writes.size()) p.active = false;
    return ProbeStep::Retired;
}
