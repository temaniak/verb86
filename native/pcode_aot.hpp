#pragma once
#include "portable_bytes.hpp"

#include "runtime_fault.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace lex480::aot {

struct State {
    std::uint8_t* ram = nullptr;
    std::uint8_t* registers = nullptr;
    std::uint8_t* scratch = nullptr;
    RuntimeFault* fault = nullptr;
    const std::uint32_t* pc = nullptr;
    const std::uint64_t* instructions = nullptr;
    std::uint64_t* interruptibleAt = nullptr;
    void* cpu = nullptr;
    void (*watchedWrite)(void*, std::uint32_t, unsigned, std::uint64_t) = nullptr;
    bool watchBus = false;
    std::uint32_t dabAddress = UINT32_MAX;
    std::uint8_t dabByte = 0;
};

struct Instruction {
    std::uint32_t pc;
    unsigned length;
    std::array<std::uint8_t, 24> bytes;
    std::uint64_t translationHash;
    std::uint32_t (*execute)(State&) noexcept;
};

const Instruction* hostInstructions(std::size_t& count);
const Instruction* z80Instructions(std::size_t& count);

inline constexpr bool dabAddress(std::uint32_t address) { return address >= 0x2000 && address < 0x4000; }

inline std::uint64_t readDab(const State& state, std::uint32_t address, unsigned width) noexcept {
    if (width == 1 && state.dabAddress == address) return state.dabByte;
    state.fault->set("Z80 PC", "DABRD instruction needs a timed byte read", *state.pc, address);
    return 0;
}

template<unsigned Width>
inline constexpr std::uint64_t mask = UINT64_MAX >> (64 - Width * 8);

template<unsigned Width>
std::int64_t signedValue(std::uint64_t value) noexcept {
    constexpr unsigned shift = 64 - Width * 8;
    return std::bit_cast<std::int64_t>(value << shift) >> shift;
}

template<unsigned Width, bool Little = false>
std::uint64_t get(const std::uint8_t* bytes) noexcept {
    if constexpr (Width == 1) {
        return *bytes;
    } else if constexpr (Width == 2) {
        std::uint16_t out;
        std::memcpy(&out, bytes, 2);
        return Little ? out : lex480::byteSwap(out);
    } else if constexpr (Width == 4) {
        std::uint32_t out;
        std::memcpy(&out, bytes, 4);
        return Little ? out : lex480::byteSwap(out);
    } else if constexpr (Width == 8) {
        std::uint64_t out;
        std::memcpy(&out, bytes, 8);
        return Little ? out : lex480::byteSwap(out);
    } else {
        std::uint64_t out = 0;
        for (unsigned i = 0; i < Width; ++i) out |= std::uint64_t{bytes[i]} << (8 * (Little ? i : Width - 1 - i));
        return out;
    }
}

template<unsigned Width, bool Little = false>
void put(std::uint8_t* bytes, std::uint64_t data) noexcept {
    if constexpr (Width == 1) {
        *bytes = static_cast<std::uint8_t>(data);
    } else if constexpr (Width == 2) {
        auto out = static_cast<std::uint16_t>(data);
        if constexpr (!Little) out = lex480::byteSwap(out);
        std::memcpy(bytes, &out, 2);
    } else if constexpr (Width == 4) {
        auto out = static_cast<std::uint32_t>(data);
        if constexpr (!Little) out = lex480::byteSwap(out);
        std::memcpy(bytes, &out, 4);
    } else if constexpr (Width == 8) {
        const auto out = Little ? data : lex480::byteSwap(data);
        std::memcpy(bytes, &out, 8);
    } else {
        for (unsigned i = 0; i < Width; ++i)
            bytes[i] = static_cast<std::uint8_t>(data >> (8 * (Little ? i : Width - 1 - i)));
    }
}

template<unsigned Width, bool Little = false>
std::uint64_t load(State& state, std::uint32_t address) noexcept {
    if constexpr (Little) {
        address &= 0xffff;
        if (dabAddress(address) || dabAddress((address + Width - 1) & 0xffff))
            return readDab(state, address, Width);
        if (address + Width > 0x10000) {
            std::uint64_t out = 0;
            for (unsigned i = 0; i < Width; ++i)
                out |= std::uint64_t{state.ram[(address + i) & 0xffff]} << (8 * i);
            return out;
        }
    } else if (address > 0x100000 - Width) {
        state.fault->set("68008 PC", "Unmapped read", *state.pc, address);
        return 0;
    }
    return get<Width, Little>(state.ram + address);
}

template<unsigned Width, bool Little = false>
void store(State& state, std::uint32_t address, std::uint64_t data) noexcept {
    if constexpr (Little) {
        address &= 0xffff;
        if (address + Width > 0x10000) {
            for (unsigned i = 0; i < Width; ++i)
                state.ram[(address + i) & 0xffff] = static_cast<std::uint8_t>(data >> (8 * i));
        } else {
            put<Width, Little>(state.ram + address, data);
        }
        if (state.watchBus && address >= 0x4000) state.watchedWrite(state.cpu, address, Width, data);
        return;
    } else if (address > 0x100000 - Width) {
        state.fault->set("68008 PC", "Unmapped write", *state.pc, address);
        return;
    }
    put<Width>(state.ram + address, data);
    if (state.watchBus)
        state.watchedWrite(state.cpu, address, Width, data);
}

} // namespace lex480::aot
