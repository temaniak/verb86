#pragma once

#include <cstddef>
#include <cstdint>

struct Lex480Controller;
namespace lex480::rom { struct Images; }

constexpr unsigned lex480LarcActionEdit = 0xffff;

struct Lex480Edit {
    std::uint32_t offset;
    std::uint32_t parameter;
    std::uint32_t value;
};

struct Lex480Event {
    std::uint64_t tick;
    std::int32_t slave;
    std::uint32_t kind;
    std::uint32_t pc;
    std::uint32_t address;
    std::uint32_t value;
    std::uint32_t size;
};

struct Lex480Metrics {
    std::uint64_t hostNanos;
    std::uint64_t z80Nanos;
    std::uint64_t hspNanos;
    std::uint64_t hostInstructions;
    bool automation;
    std::uint64_t hostCpuNanos;
    std::uint64_t hostSpecializedInstructions;
    std::uint64_t z80Instructions;
    std::uint64_t z80SpecializedInstructions;
};

struct Lex480CpuState {
    std::uint64_t tick;
    std::uint64_t instructions;
    std::uint64_t interruptibleAt;
    std::uint64_t irqCount;
    std::uint32_t pc;
    std::uint32_t registerCount;
    std::int32_t irqReturn;
    bool irqPending;
    std::uint32_t registers[32];
    const std::uint8_t* ram;
    std::uint32_t ramSize;
};

enum class Lex480FactoryControlMode : std::uint8_t { RomLarc, Native };
using Lex480TwinDelaysMode = Lex480FactoryControlMode;
using Lex480DoubleDelayMode = Lex480FactoryControlMode;
using Lex480LargeHallMode = Lex480FactoryControlMode;

extern "C" {
Lex480Controller* lex480_controller_create(const char* prepared, const std::uint16_t* rows,
                                           const std::uint16_t* candidates, char* error, std::size_t capacity);
Lex480Controller* lex480_controller_create_with_rom(const char* prepared, const std::uint16_t* rows,
                                                    const std::uint16_t* candidates, const lex480::rom::Images*,
                                                    char* error, std::size_t capacity);
Lex480Controller* lex480_controller_create_factory_control(const char* prepared, const std::uint16_t* rows,
                                                            const std::uint16_t* candidates, const lex480::rom::Images*,
                                                            unsigned programNumber, Lex480FactoryControlMode,
                                                            char* error, std::size_t capacity);
Lex480Controller* lex480_controller_create_twin_delays(const char* prepared, const std::uint16_t* rows,
                                                       const std::uint16_t* candidates, const lex480::rom::Images*,
                                                       unsigned programNumber, Lex480TwinDelaysMode,
                                                       char* error, std::size_t capacity);
Lex480Controller* lex480_controller_create_double_delay(const char* prepared, const std::uint16_t* rows,
                                                        const std::uint16_t* candidates, const lex480::rom::Images*,
                                                        Lex480DoubleDelayMode, char* error, std::size_t capacity);
Lex480Controller* lex480_controller_create_large_hall(const char* prepared, const std::uint16_t* rows,
                                                      const std::uint16_t* candidates, const lex480::rom::Images*,
                                                      Lex480LargeHallMode, char* error, std::size_t capacity);
void lex480_controller_destroy(Lex480Controller*);
bool lex480_controller_prepare_audio(Lex480Controller*) noexcept;
// Configure diagnostic capture before rendering. Bus events are still applied.
void lex480_controller_set_event_trace(Lex480Controller*, bool enabled) noexcept;
unsigned lex480_controller_edit_space(const Lex480Controller*) noexcept;
// Two nine-bit magnitude/sign words, with the left channel in the low bits.
std::uint32_t lex480_controller_pitch_readout(const Lex480Controller*) noexcept;
void lex480_controller_clear_audio(Lex480Controller*) noexcept;
int lex480_controller_render(Lex480Controller*, const std::uint32_t* input, std::int32_t* output,
                              unsigned frames, const Lex480Edit* edits, unsigned editCount,
                              Lex480Metrics* metrics) noexcept;
const char* lex480_controller_error(const Lex480Controller*);
const Lex480Event* lex480_controller_events(const Lex480Controller*, unsigned* count);
void lex480_controller_state(const Lex480Controller*, int cpu, Lex480CpuState*);
void lex480_controller_prom_usage(const Lex480Controller*, std::uint16_t* rows, std::uint8_t* used);
std::uint64_t lex480_controller_wcs_writes(const Lex480Controller*, unsigned slave);
void lex480_controller_count_host(Lex480Controller*, std::uint32_t* counts, unsigned length);
void lex480_controller_count_z80(Lex480Controller*, unsigned slave, std::uint32_t* counts, unsigned length);
}
