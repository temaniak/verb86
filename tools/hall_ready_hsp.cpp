// Instruction-level peer for the private mailbox readiness experiment.
#include "pcode_cpu.hpp"

#include <exception>

namespace {
struct Peer {
    lex480::RuntimeFault fault;
    lex480::PcodeCpu cpu;
    Peer(const char* directory, const char* name) : cpu(directory, name, true, fault) {
        cpu.setWatch(lex480::PcodeCpu::Watch::Slave);
    }
};
}

extern "C" {
Peer* ready_open(const char* directory, const char* name) {
    try { return new Peer(directory, name); }
    catch (const std::exception&) { return nullptr; }
}
void ready_close(Peer* peer) { delete peer; }
unsigned ready_pc(Peer* peer) { return peer->cpu.pc(); }
const unsigned char* ready_memory(Peer* peer) { return peer->cpu.ram().data(); }
void ready_write(Peer* peer, unsigned address, unsigned byte) { peer->cpu.put(address, byte, 1); }
const char* ready_error(Peer* peer) { return peer->fault.reason; }

bool ready_int(Peer* peer) {
    if (peer->cpu.instructions < peer->cpu.interruptibleAt) return false;
    peer->cpu.im1();
    return true;
}

// Return the actual peripheral write address, or zero when none was issued.
unsigned ready_step(Peer* peer) {
    auto& cpu = peer->cpu;
    cpu.clearWrites();
    cpu.step();
    for (const auto& event : cpu.captured())
        if (event.address >= 0x4000 && event.address <= 0x4003) return event.address;
    return 0;
}
}
