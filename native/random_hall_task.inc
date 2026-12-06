// Random Hall task A. Only the exact ROM services reached
// by 0x72106 are adapted here. Controller RAM and the Z80 and HSP are shared.
Controller::HostContext Controller::readHostContext() const {
    const auto& host = *legacyHost;
    HostContext context;
    context.pc = host.pc();
    const auto count = host.registerNames().size();
    for (unsigned index = 0; index < count; ++index)
        context.registers[index] = host.reg(index);
    return context;
}

void Controller::restoreHostContext(const HostContext& context) {
    auto& host = *legacyHost;
    host.jump(context.pc);
    const auto count = host.registerNames().size();
    for (unsigned index = 0; index < count; ++index)
        host.setReg(index, context.registers[index]);
}

bool Controller::freezeRunnable() const {
    return freeze.live && (freeze.slave >= 0
        ? slaves[freeze.slave].interruptDone(cursor)
        : freeze.wake <= irqNumber);
}

int Controller::activeMailbox() const {
    if (nativeFreeze.slave >= 0) return nativeFreeze.slave;
    return freeze.slave >= 0 ? freeze.slave : waitingSlave;
}

bool Controller::pendingHost() const {
    return editing || queuedEdits || freeze.slave >= 0 || freezeRunnable() ||
           nativeFreeze.slave >= 0 || nativeFreezeRunnable();
}

void Controller::runFreeze() {
    auto& host = *legacyHost;
    const auto foreground = readHostContext();
    restoreHostContext(freeze.context);
    inFreeze = true;
    if (freeze.slave >= 0) {
        returnHost(0);
        freeze.slave = -1;
    }
    for (unsigned step = 0; step < 500000 && !fault; ++step) {
        if (host.pc() == sentinel) {
            fail("Random Hall task A returned without its kernel delete service");
            break;
        }
        if (host.pc() == 0x9845e) {
            const auto caller = host.value(host.reg(hostSp), 4);
            const auto delay = argument(0);
            if ((caller == 0x7212c || caller == 0x722fa) ? delay != 50 :
                caller != 0x72cb6 || delay != 1) {
                fail("Unverified Random Hall task sleep", caller);
                break;
            }
            // TRAP0 #0c wakes on the 50th IRQ5 in the 68008 kernel trace.
            // The wrapper puts the duration in D1 and returns D0=0.
            host.setReg(hostD1, delay);
            freeze.wake = irqNumber + delay;
            returnHost(0);
            freeze.context = readHostContext();
            break;
        }
        if (host.pc() == 0x89930) {
            const auto id = slaveArgument();
            if (fault) break;
            if (slaves[id].irqPending || slaves[id].irqReturn >= 0) {
                fail("Random Hall task attempted to acquire a busy mailbox", id);
                break;
            }
            freeze.slave = id;
            slaves[id].irqPending = true;
            freeze.context = readHostContext();
            break;
        }
        if (!checkHostPc() || (!hostBoundary() && !host.step()) || !freeze.live) break;
        if (step == 499999) fail("Random Hall task exceeded its instruction bound", host.pc());
    }
    inFreeze = false;
    restoreHostContext(foreground);
}

bool Controller::freezeServices() {
    auto& host = *legacyHost;
    switch (host.pc()) {
    case 0x98544: {
        if (host.value(0xbe70, 2) != 0x67) return false;
        const auto caller = host.value(host.reg(hostSp), 4);
        const auto entry = argument(0);
        if (inFreeze || (caller != 0x72b1c && caller != 0x72c4a) ||
            entry != 0x72106 || argument(1) != 0x2c || argument(2) != 5 || freeze.live)
            return false;
        // Task entry register values from the original kernel trace. The
        // private stack top matches the original 0x2c task's first dispatch.
        freeze.context = readHostContext();
        freeze.context.pc = entry;
        freeze.context.registers[hostSp] = 0x51fa;
        freeze.context.registers[hostD0] = 0;
        freeze.context.registers[hostD1] = 5;
        freeze.context.registers[hostD2] = 0x2c;
        freeze.context.registers[hostD3] = 1;
        freeze.context.registers[hostA0] = 0x5fa;
        host.put(0x51fa, sentinel, 4);
        host.put(argument(3), 0, 4);
        returnHost(0);
        freeze.live = true;
        runFreeze();
        return true;
    }
    case 0x9856c: {
        if (host.value(0xbe70, 2) != 0x67) return false;
        const auto caller = host.value(host.reg(hostSp), 4);
        const auto task = argument(0);
        if (argument(1) != 0) return false;
        if (task == 0 && inFreeze &&
            (caller == 0x721bc || caller == 0x722a2 || caller == 0x723ce || caller == 0x7249e)) {
            // The running task deletes itself. The scheduler does not return
            // to its now-released stack or to the wrapper's result store.
            freeze.live = false;
            return true;
        }
        if (task == 0x2c && !inFreeze &&
            (caller == 0x72ae0 || caller == 0x72c0e || caller == 0x72e4a)) {
            const unsigned status = freeze.live ? 0 : 1;
            freeze.live = false;
            host.put(argument(2), status, 4);
            returnHost(status);
            return true;
        }
        break;
    }
    case 0x72cc2:
    case 0x72b96: case 0x72bb8:
    case 0x72d14: case 0x72d36: {
        // These real instructions directly access the slave RAM aperture.
        const auto pc = host.pc();
        const auto address = host.reg(hostA0);
        const auto id = address == slaveBus[0] ? 0 : address == slaveBus[1] ? 1 : -1;
        if (id < 0) {
            fail("Random Hall direct aperture used an unknown slave", address);
            return true;
        }
        const auto offset = pc == 0x72cc2 ? 0x1f06 : 0x1321;
        if (pc == 0x72cc2)
            host.put(address + offset, slaves[id].cpu.value(offset, 1), 1);
        if (host.step() && pc != 0x72cc2) {
            const auto value = host.value(address + offset, 1);
            slaves[id].cpu.put(offset, value, 1);
            emit(cursor, id, HostRam, pc, offset, value, 1);
        }
        return true;
    }
    default:
        break;
    }
    return false;
}
