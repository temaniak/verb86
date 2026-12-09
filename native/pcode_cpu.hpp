#pragma once

#include "pcode_aot.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace lex480 {

// This reader is used during preparation, before any processing callback.
class PreparedFile {
public:
    PreparedFile(const std::filesystem::path&, std::uint32_t marker);
    std::uint8_t u8();
    std::uint16_t u16();
    std::uint32_t u32();
    std::uint64_t u64();
    std::vector<std::uint8_t> bytes(std::size_t);
    std::string name();
    void finish() const;

private:
    std::uint64_t integer(unsigned width);
    std::vector<std::uint8_t> data;
    std::size_t cursor = 0;
};

struct BusWrite {
    std::uint32_t pc;
    std::uint32_t address;
    std::uint32_t value;
    unsigned size;
};

class PcodeCpu {
public:
    enum class Watch { Off, Slave, Peak, PitchAperture, SlaveAperture, PrimeAperture };
    struct Register {
        std::string name;
        std::uint32_t offset;
        unsigned size;
    };

    PcodeCpu(const std::filesystem::path& prepared, std::string_view name, bool littleEndian, RuntimeFault&);
    std::uint32_t pc() const { return counter; }
    void jump(std::uint32_t);
    bool step();
    bool inHostArithmetic() const {
        return counter - arithmeticBegin < arithmeticEnd - arithmeticBegin && hostArithmetic != nullptr;
    }
    unsigned runHostArithmetic(unsigned instructionLimit);
    void im1();
    void resetZ80(std::span<const std::uint8_t> firmware);
    void setDabRead(std::uint32_t address, std::uint8_t byte) {
        nativeState.dabAddress = address;
        nativeState.dabByte = byte;
    }
    std::uint32_t value(std::uint32_t address, unsigned size) const;
    void put(std::uint32_t address, std::uint32_t value, unsigned size);
    void copyTo(std::uint32_t destination, const PcodeCpu&, std::uint32_t source, unsigned size);
    void putBytes(std::uint32_t address, std::span<const std::uint8_t>);
    std::uint32_t reg(unsigned index) const;
    std::uint32_t stackPointer() const { return reg(sp); }
    void setReg(unsigned index, std::uint32_t value);
    unsigned registerIndex(std::string_view name) const;
    std::span<const BusWrite> captured() const { return {writes.data(), writeCount}; }
    void clearWrites() { writeCount = 0; }
    std::span<const std::uint8_t> ram() const { return memory; }
    std::span<const Register> registerNames() const { return names; }
    void bindZ80ImmediateWord(std::uint32_t address);
    void addZ80Call(std::uint16_t address, std::uint16_t target);
    void addZ80BootWord(std::uint16_t address, std::uint8_t opcode, std::uint16_t target);
    void countInstructions(std::span<std::uint32_t> counters) { visits = counters; }
    void setWatch(Watch mode) {
        watch = mode;
        nativeState.watchBus = mode != Watch::Off;
    }

    std::uint64_t instructions = 0;
    std::uint64_t interruptibleAt = INT64_MAX;
    std::uint64_t specializedInstructions = 0;

private:
    enum class Space : std::uint8_t { None, Constant, Register, Unique, Memory, Other, LocalByte, Local };
    struct Operand {
        union {
            std::uint64_t offset{};
            std::uint8_t* local;
        };
        Space space{};
        std::uint8_t width{};
    };
    struct Op {
        Operand out, first, second, third;
        std::uint8_t code;
        std::uint8_t userop;
        std::uint8_t localWidth = 0;
    };
    struct Instruction {
        std::array<std::uint8_t, 24> bytes;
        std::uint32_t opBegin;
        std::uint32_t nextVersion;
        std::uint16_t opCount;
        std::uint8_t length;
        bool fixExtend;
        bool divuIndirect;
        std::uint8_t testedBitMask = 0;
        std::uint64_t signature;
        std::uint64_t signatureMask;
        const aot::Instruction* compiled;
    };

    void fail(const char* reason, std::uint32_t detail = 0) const noexcept;
    std::uint32_t normalize(std::uint32_t) const;
    bool checkAddress(std::uint32_t, unsigned) const;
    static Operand readOperand(PreparedFile&);
    template<bool LE> bool execute();
    void finishBitTest(const Instruction&);
    template<bool LE> std::uint64_t readMemory(std::uint32_t address, unsigned size) const;
    template<bool LE> std::uint64_t readProgramData(std::uint32_t address, unsigned size) const;
    template<bool LE> void writeMemory(std::uint32_t address, unsigned size, std::uint64_t value);
    template<bool LE> std::uint64_t read(const Operand&) const;
    template<bool LE> void write(const Operand&, std::uint64_t);
    void noteWrite(std::uint32_t address, unsigned size, std::uint64_t value);
    template<bool LE> void arithmetic(const Op&);
    static bool byteArithmetic(const Op&);
    template<bool LE, unsigned Width> static bool localArithmetic(const Op&);
    void divideUnsignedWordIndirect(const Instruction&);
    void bindSpecialized();
    void bindLocalOperands();
    std::uint64_t translationHash(const Instruction&) const;

    RuntimeFault& fault;
    std::string label;
    bool little;
    std::uint32_t counter;
    std::uint32_t counterRegister;
    unsigned counterSize;
    std::uint32_t memorySpace;
    unsigned sp, xf = 0, cf = 0, vf = 0, nf = 0, zf = 0;
    unsigned z80FlagsOffset = 0;
    std::array<unsigned, 8> dataRegisters{}, addressRegisters{};
    std::vector<Register> names;
    std::vector<std::uint8_t> memory, registers, unique;
    Watch watch = Watch::Off;
    aot::State nativeState;
    std::vector<std::uint32_t> codeAt;
    std::span<std::uint32_t> visits;
    std::vector<Instruction> code;
    std::vector<Op> operations;
    std::array<BusWrite, 32> writes;
    std::size_t writeCount = 0;

    // The 4.10 arithmetic library has no board or kernel service entry points.
    static constexpr unsigned arithmeticBegin = 0x98800, arithmeticEnd = 0x991d0;
    struct ArithmeticOp {
        std::uint64_t signature{}, mask{};
        decltype(aot::Instruction::execute) execute{};
    };
    using ArithmeticTable = std::array<ArithmeticOp, (arithmeticEnd - arithmeticBegin) / 2>;
    std::unique_ptr<ArithmeticTable> hostArithmetic;
};

} // namespace lex480
