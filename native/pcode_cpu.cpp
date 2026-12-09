#include "pcode_cpu.hpp"
#include "portable_bytes.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#ifdef LEX480_EXTERNAL_ROM
#include <map>
#include <memory>
#include <mutex>
#ifdef _WIN32
#include <juce_core/juce_core.h>
#else
#include <zlib.h>
#endif
#endif

namespace lex480 {
namespace {

constexpr std::uint32_t noCode = UINT32_MAX;
constexpr std::uint32_t peakA = 0x48000 + 0x1ef0;
constexpr std::uint32_t peakB = 0x4c000 + 0x1ef0;
constexpr std::uint32_t pcodeMarker = 0x4c345031; // L4P1
constexpr auto maxPreparedSize = 128u << 20;
constexpr auto maxInstructions = 1u << 20;

// Opcode numbers in Ghidra 12.1.4 PcodeOp, also written in L4P1.
enum Code : std::uint8_t {
    Copy = 1, Load, Store, Branch, Cbranch, BranchIndirect, Call, CallIndirect, CallOther, Return,
    Equal, NotEqual, SignedLess, SignedLessEqual, Less, LessEqual, ZeroExtend, SignExtend,
    Add, Subtract, Carry, SignedCarry, SignedBorrow, TwosComplement, Complement,
    Xor, And, Or, Left, Right, SignedRight, Multiply, Divide, SignedDivide, Remainder,
    SignedRemainder, BoolNegate, BoolXor, BoolAnd, BoolOr,
    Piece = 62, Subpiece, Popcount = 72, LeadingZeros,
};

std::uint64_t mask(unsigned width) { return UINT64_MAX >> (64 - width * 8); }

std::int64_t signedValue(std::uint64_t value, unsigned width) {
    unsigned shift = 64 - width * 8;
    return std::bit_cast<std::int64_t>(value << shift) >> shift;
}

template<bool LE>
std::uint64_t unpack(const std::uint8_t* p, unsigned width) {
    if (width == 1) return *p;
    if (width == 2) {
        std::uint16_t x;
        std::memcpy(&x, p, sizeof(x));
        return LE ? x : lex480::byteSwap(x);
    }
    if (width == 4) {
        std::uint32_t x;
        std::memcpy(&x, p, sizeof(x));
        return LE ? x : lex480::byteSwap(x);
    }
    if (width == 8) {
        std::uint64_t x;
        std::memcpy(&x, p, sizeof(x));
        return LE ? x : lex480::byteSwap(x);
    }
    std::uint64_t result = 0;
    for (unsigned i = 0; i < width; ++i)
        result |= std::uint64_t{p[i]} << (8 * (LE ? i : width - 1 - i));
    return result;
}

template<bool LE>
void pack(std::uint8_t* p, unsigned width, std::uint64_t value) {
    if (width == 1) {
        *p = static_cast<std::uint8_t>(value);
    } else if (width == 2) {
        auto x = static_cast<std::uint16_t>(value);
        if constexpr (!LE) x = lex480::byteSwap(x);
        std::memcpy(p, &x, sizeof(x));
    } else if (width == 4) {
        auto x = static_cast<std::uint32_t>(value);
        if constexpr (!LE) x = lex480::byteSwap(x);
        std::memcpy(p, &x, sizeof(x));
    } else if (width == 8) {
        auto x = LE ? value : lex480::byteSwap(value);
        std::memcpy(p, &x, sizeof(x));
    } else {
        for (unsigned i = 0; i < width; ++i)
            p[i] = static_cast<std::uint8_t>(value >> (8 * (LE ? i : width - 1 - i)));
    }
}

bool watchedSlave(std::uint32_t address) {
    if (address >= 0x8000 || (address >= 0x4000 && address <= 0x4003)) return true;
    switch ((address & ~0x400u) & 0xff80) {
    case 0x4300: case 0x6300: case 0x4280: case 0x6280: case 0x4180: case 0x6180:
        return (address & 0x7f) < 80;
    default:
        return false;
    }
}

#ifdef LEX480_EXTERNAL_ROM
constexpr std::uint32_t dictionaryMarker = 0x4c344431; // L4D1
constexpr std::uint32_t indexMarker = 0x4c344931; // L4I1
constexpr std::size_t dictionaryIdSize = 32;

struct PcodeDictionary {
    std::vector<std::uint8_t> identity;
    std::vector<std::uint32_t> offsets;
    std::vector<std::uint8_t> records;

    explicit PcodeDictionary(const std::filesystem::path& path) {
        PreparedFile file(path, dictionaryMarker);
        identity = file.bytes(dictionaryIdSize);
        const auto count = file.u32();
        if (count > maxInstructions || file.u32() != 0)
            throw std::runtime_error("Invalid prepared instruction dictionary");
        offsets.reserve(count + 1);
        offsets.push_back(0);
        for (unsigned i = 0; i < count; ++i) {
            const auto offset = file.u32();
            if (offset <= offsets.back())
                throw std::runtime_error("Unordered prepared instruction offsets");
            offsets.push_back(offset);
        }
        records = file.bytes(offsets.back());
        file.finish();
    }

    std::span<const std::uint8_t> run(std::uint32_t first, std::uint32_t count) const {
        const auto recordCount = offsets.size() - 1;
        if (first >= recordCount || count > recordCount - first)
            throw std::runtime_error("Prepared instruction run exceeds dictionary");
        return std::span(records).subspan(offsets[first], offsets[first + count] - offsets[first]);
    }
};

const PcodeDictionary& readPcodeDictionary(const std::filesystem::path& path) {
    // This cache is shared by AU instances. Both callers prepare processors
    // before rendering, so neither the lock nor the file reads enter Render.
    static std::mutex mutex;
    static std::map<std::filesystem::path, PcodeDictionary> dictionaries;
    std::lock_guard lock(mutex);
    return dictionaries.try_emplace(path, path).first->second;
}

std::vector<std::uint8_t> expandPcode(PreparedFile& index, const std::filesystem::path& path) {
    const auto identity = index.bytes(dictionaryIdSize);
    const auto entries = index.u32();
    const auto size = index.u32();
    constexpr std::size_t headerSize = 8;
    if (entries > maxInstructions || size < headerSize || size > maxPreparedSize)
        throw std::runtime_error("Invalid indexed instruction table size");
    const auto& dictionary = readPcodeDictionary(path.parent_path().parent_path() / "code/instructions.dict");
    if (identity != dictionary.identity)
        throw std::runtime_error("Prepared instruction dictionary identity differs");

    std::vector<std::uint8_t> program;
    program.reserve(size);
    program.resize(headerSize);
    pack<false>(program.data(), 4, pcodeMarker);
    pack<false>(program.data() + 4, 4, entries);
    for (auto remaining = entries; remaining;) {
        const auto first = index.u32();
        const auto count = index.u32();
        if (!count || count > remaining)
            throw std::runtime_error("Invalid indexed instruction count");
        const auto run = dictionary.run(first, count);
        if (run.size() > size - program.size())
            throw std::runtime_error("Indexed instructions exceed declared size");
        program.insert(program.end(), run.begin(), run.end());
        remaining -= count;
    }
    if (program.size() != size)
        throw std::runtime_error("Truncated indexed instructions");
    index.finish();
    return program;
}
#endif

} // namespace

PreparedFile::PreparedFile(const std::filesystem::path& path, std::uint32_t marker) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
#ifdef LEX480_EXTERNAL_ROM
    if (!input) {
        const auto gzipPath = path.string() + ".gz";
#ifdef _WIN32
        auto source = juce::File(juce::String(path.wstring().c_str()) + ".gz").createInputStream();
        if (!source) throw std::runtime_error("Missing prepared file " + gzipPath);
        juce::GZIPDecompressorInputStream zip(source.get(), false, juce::GZIPDecompressorInputStream::gzipFormat);
#else
        const std::unique_ptr<gzFile_s, decltype(&gzclose)> zip(gzopen(gzipPath.c_str(), "rb"), gzclose);
        if (!zip) throw std::runtime_error("Missing prepared file " + gzipPath);
#endif
        std::array<std::uint8_t, 64 * 1024> chunk;
        for (;;) {
#ifdef _WIN32
            const auto count = zip.read(chunk.data(), static_cast<int>(chunk.size()));
#else
            const auto count = gzread(zip.get(), chunk.data(), static_cast<unsigned>(chunk.size()));
#endif
            if (count < 0 || data.size() + static_cast<std::size_t>(count) > maxPreparedSize)
                throw std::runtime_error("Invalid compressed prepared file " + gzipPath);
            if (!count) break;
            data.insert(data.end(), chunk.begin(), chunk.begin() + count);
        }
        const auto storedMarker = u32();
        if (marker == pcodeMarker && storedMarker == indexMarker) {
            data = expandPcode(*this, path);
            cursor = 4;
        } else if (storedMarker != marker) {
            throw std::runtime_error("Prepared file format mismatch in " + gzipPath);
        }
        return;
    }
#endif
    auto length = input.tellg();
    if (!input || length < 4 || length > maxPreparedSize)
        throw std::runtime_error("Invalid prepared file " + path.string());
    data.resize(static_cast<std::size_t>(length));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(data.data()), length) || u32() != marker)
        throw std::runtime_error("Prepared file format mismatch in " + path.string());
}

std::uint64_t PreparedFile::integer(unsigned width) {
    if (width > data.size() - cursor) throw std::runtime_error("Truncated prepared integer");
    const auto value = unpack<false>(data.data() + cursor, width);
    cursor += width;
    return value;
}

std::uint8_t PreparedFile::u8() { return static_cast<std::uint8_t>(integer(1)); }
std::uint16_t PreparedFile::u16() { return static_cast<std::uint16_t>(integer(2)); }
std::uint32_t PreparedFile::u32() { return static_cast<std::uint32_t>(integer(4)); }
std::uint64_t PreparedFile::u64() { return integer(8); }

std::vector<std::uint8_t> PreparedFile::bytes(std::size_t size) {
    if (size > data.size() - cursor) throw std::runtime_error("Truncated prepared bytes");
    auto start = data.begin() + cursor;
    cursor += size;
    return {start, start + size};
}

std::string PreparedFile::name() {
    auto raw = bytes(u16()); // Java DataOutputStream.writeUTF, restricted to ASCII register names.
    return {raw.begin(), raw.end()};
}

void PreparedFile::finish() const {
    if (cursor != data.size()) throw std::runtime_error("Trailing bytes in prepared file");
}

PcodeCpu::Operand PcodeCpu::readOperand(PreparedFile& file) {
    const auto space = static_cast<Space>(file.u8());
    if (space == Space::None) return {};
    const auto width = file.u8();
    if (width == 0 || width > 8 || space > Space::Other)
        throw std::runtime_error("Invalid prepared operand");
    const auto offset = file.u64();
    return {.offset = space == Space::Constant ? offset & mask(width) : offset, .space = space, .width = width};
}

PcodeCpu::PcodeCpu(const std::filesystem::path& prepared, std::string_view name, bool littleEndian,
                   RuntimeFault& runtimeFault)
    : fault(runtimeFault), label(name), little(littleEndian) {
    PreparedFile state(prepared / (label + ".state"), 0x4c343831);
    if (state.u8() != little) throw std::runtime_error("Prepared CPU byte order differs");
    counter = state.u32();
    instructions = state.u64();
    interruptibleAt = state.u64();
    counterRegister = state.u32();
    counterSize = state.u32();
    memorySpace = state.u32();
    const auto count = state.u32();
    if (count > 64) throw std::runtime_error("Too many named prepared registers");
    for (unsigned i = 0; i < count; ++i) names.push_back({state.name(), state.u32(), state.u32()});
    registers = state.bytes(state.u32());
    memory = state.bytes(state.u32());
    state.finish();
    if (memory.size() != (little ? 0x10000u : 0x100000u))
        throw std::runtime_error("Prepared CPU memory has wrong size");
    for (const auto& reg : names) {
        if (reg.size == 0 || reg.size > 4 || reg.offset + std::uint64_t{reg.size} > registers.size())
            throw std::runtime_error("Prepared register exceeds byte backing");
    }
    if (counterSize == 0 || counterSize > 4 || counterRegister + std::uint64_t{counterSize} > registers.size())
        throw std::runtime_error("Prepared PC storage exceeds byte backing");
    sp = registerIndex("SP");
    if (little) {
        z80FlagsOffset = names[registerIndex("AF")].offset;
    } else {
        xf = registerIndex("XF");
        cf = registerIndex("CF");
        vf = registerIndex("VF");
        nf = registerIndex("NF");
        zf = registerIndex("ZF");
        for (unsigned i = 0; i < dataRegisters.size(); ++i)
            dataRegisters[i] = registerIndex("D" + std::to_string(i));
        for (unsigned i = 0; i < addressRegisters.size() - 1; ++i)
            addressRegisters[i] = registerIndex("A" + std::to_string(i));
        addressRegisters.back() = sp;
    }

    PreparedFile program(prepared / (label + ".pcode"), pcodeMarker);
    const auto entries = program.u32();
    if (entries > maxInstructions) throw std::runtime_error("Too many prepared instructions");
    codeAt.assign(memory.size(), noCode);
    code.reserve(entries);
    std::size_t tempSize = 1;
    for (unsigned i = 0; i < entries; ++i) {
        const auto address = program.u32();
        const auto length = program.u8();
        Instruction insn{};
        if (address >= memory.size() || length == 0 || length > insn.bytes.size())
            throw std::runtime_error("Invalid prepared instruction address or length");
        auto bytes = program.bytes(length);
        std::copy(bytes.begin(), bytes.end(), insn.bytes.begin());
        insn.length = length;
        if (length <= 8) {
            std::memcpy(&insn.signature, insn.bytes.data(), 8);
            insn.signatureMask = mask(length);
        }
        if (little) {
            const bool cb = length == 2 && bytes[0] == 0xcb;
            const bool indexed = length == 4 && (bytes[0] == 0xdd || bytes[0] == 0xfd) && bytes[1] == 0xcb;
            if ((cb || indexed) && (bytes.back() & 0xc0) == 0x40)
                insn.testedBitMask = 1u << ((bytes.back() >> 3) & 7);
        } else if (length >= 2) {
            const auto opcode = unpack<false>(insn.bytes.data(), 2);
            insn.fixExtend = (opcode & 0xf130) == 0xd100 && (opcode & 0xc0) != 0xc0;
            insn.divuIndirect = (opcode & 0xf1f8) == 0x80d0; // DIVU.W (An),Dn
        }
        insn.opCount = program.u16();
        insn.opBegin = static_cast<std::uint32_t>(operations.size());
        insn.nextVersion = codeAt[address];
        codeAt[address] = static_cast<std::uint32_t>(code.size());
        code.push_back(insn);
        for (unsigned j = 0; j < insn.opCount; ++j) {
            Op op{};
            op.code = program.u8();
            op.userop = program.u8();
            for (auto* operand : {&op.out, &op.first, &op.second, &op.third}) {
                *operand = readOperand(program);
                if (operand->space == Space::Unique) {
                    if (operand->offset >= 65536) throw std::runtime_error("Prepared temporary exceeds byte backing");
                    tempSize = std::max(tempSize, static_cast<std::size_t>(operand->offset) + operand->width);
                }
                if (operand->space == Space::Register &&
                    (operand->offset > registers.size() || operand->width > registers.size() - operand->offset))
                    throw std::runtime_error("Prepared register operand exceeds byte backing");
            }
            operations.push_back(op);
        }
    }
    program.finish();
    unique.resize(tempSize);
    nativeState = {memory.data(), registers.data(), unique.data(), &fault, &counter,
                   &instructions, &interruptibleAt, this,
                   [](void* cpu, std::uint32_t address, unsigned size, std::uint64_t value) {
                       static_cast<PcodeCpu*>(cpu)->noteWrite(address, size, value);
                   }, false};
    bindSpecialized();
    bindLocalOperands();
    jump(counter);
}

std::uint64_t PcodeCpu::translationHash(const Instruction& instruction) const {
    std::uint64_t hash = 14695981039346656037ull;
    const auto add = [&](std::uint8_t byte) { hash = (hash ^ byte) * 1099511628211ull; };
    const auto end = instruction.opBegin + instruction.opCount;
    for (auto index = instruction.opBegin; index < end; ++index) {
        const auto& op = operations[index];
        add(op.code);
        add(op.userop);
        for (const auto* operand : {&op.out, &op.first, &op.second, &op.third}) {
            add(static_cast<std::uint8_t>(operand->space));
            add(operand->width);
            for (unsigned i = 0; i < 8; ++i)
                add(static_cast<std::uint8_t>(operand->offset >> (i * 8)));
        }
    }
    return hash;
}

void PcodeCpu::bindSpecialized() {
    std::size_t count = 0;
    const aot::Instruction* compiled = nullptr;
#ifdef LEX480_PRECOMPILED_HOST
    if (!little) compiled = aot::hostInstructions(count);
#endif
#ifdef LEX480_PRECOMPILED_Z80
    if (little) compiled = aot::z80Instructions(count);
#endif
    for (const auto& entry : std::span(compiled, count)) {
        if (entry.pc >= codeAt.size()) continue;
        for (auto index = codeAt[entry.pc]; index != noCode; index = code[index].nextVersion) {
            auto& candidate = code[index];
            if (candidate.divuIndirect) continue; // Generated SLEIGH also lacks quotient overflow.
            if (candidate.length == entry.length && candidate.bytes == entry.bytes &&
                translationHash(candidate) == entry.translationHash) {
                candidate.compiled = &entry;
                break;
            }
        }
    }
    if (!little && count && counterSize == 4) {
        hostArithmetic = std::make_unique<ArithmeticTable>();
        for (unsigned pc = arithmeticBegin; pc < arithmeticEnd; pc += 2) {
            const auto index = codeAt[pc];
            if (index == noCode) continue;
            const auto& op = code[index];
            if (op.compiled && op.signatureMask && !op.fixExtend)
                (*hostArithmetic)[(pc - arithmeticBegin) / 2] =
                    {op.signature, op.signatureMask, op.compiled->execute};
        }
    }
}

void PcodeCpu::bindLocalOperands() {
    // Both backing arrays have reached their final size. The specialization
    // hashes above use the original serialized offsets.
    // Used only by read operands. Never a destination of emulated writes.
    static constinit auto byteConstants = [] {
        std::array<std::uint8_t, 256> values{};
        for (unsigned i = 0; i < values.size(); ++i) values[i] = static_cast<std::uint8_t>(i);
        return values;
    }();
    static constexpr std::array byteOperations{Copy, ZeroExtend, Add, Subtract, TwosComplement,
        Complement, Xor, BoolXor, And, BoolAnd, Or, BoolOr, BoolNegate, Equal, NotEqual, Less, LessEqual,
        SignedLess, SignedLessEqual, Carry, SignedCarry, SignedBorrow, Left, Right, SignedRight};
    for (auto& operation : operations) {
        for (auto* operand : {&operation.out, &operation.first, &operation.second, &operation.third}) {
            std::uint8_t* base;
            if (operand->space == Space::Register) base = registers.data();
            else if (operand->space == Space::Unique) base = unique.data();
            else continue;
            operand->local = base + operand->offset;
            operand->space = operand->width == 1 ? Space::LocalByte : Space::Local;
        }
        const auto width = operation.out.width;
        if (width != 1 && width != 2 && width != 4) continue;
        const auto localSpace = width == 1 ? Space::LocalByte : Space::Local;
        const auto direct = [&](const Operand& operand) {
            return operand.width == width && (operand.space == localSpace || operand.space == Space::Constant);
        };
        if (operation.out.space != localSpace || !direct(operation.first)) continue;
        const auto& rhs = operation.second;
        // SLEIGH encodes a byte shift's count as a four-byte constant.
        const bool byteShift = width == 1 && rhs.space == Space::Constant && rhs.offset <= UINT8_MAX &&
            (operation.code == Left || operation.code == Right || operation.code == SignedRight);
        if (rhs.space != Space::None && !direct(rhs) && !byteShift) continue;
        if (width == 1) {
            if (std::find(byteOperations.begin(), byteOperations.end(), operation.code) == byteOperations.end()) continue;
            for (auto* operand : {&operation.first, &operation.second}) {
                if (operand->space == Space::None || operand->space == Space::Constant) {
                    operand->local = byteConstants.data() + operand->offset;
                    if (operand->space == Space::Constant) operand->space = Space::LocalByte;
                }
            }
        }
        operation.localWidth = width;
    }
}

void PcodeCpu::bindZ80ImmediateWord(std::uint32_t address) {
    // The guest can replace these operands between instruction fetches.
    // Retain the SLEIGH operation and its opcode check, with a live operand.
    if (!little || address >= memory.size() - 2)
        throw std::runtime_error("Invalid Z80 immediate address");
    const auto opcode = memory[address];
    const auto immediate = value(address + 1, 2);
    auto index = codeAt[address];
    while (index != noCode) {
        const auto& candidate = code[index];
        if (candidate.length == 3 && candidate.bytes[0] == opcode &&
            unpack<true>(candidate.bytes.data() + 1, 2) == immediate) break;
        index = candidate.nextVersion;
    }
    if (index == noCode || code[index].opCount != 1)
        throw std::runtime_error("Missing Z80 word-immediate instruction");
    auto& instruction = code[index];
    auto& op = operations[instruction.opBegin];
    if (opcode == 0x01 && op.code == Copy) {
        const auto& bc = names[registerIndex("BC")];
        if (op.out.space != Space::Local || op.out.local != registers.data() + bc.offset ||
            op.out.width != 2 || op.first.space != Space::Constant ||
            op.first.width != 2 || op.first.offset != immediate)
            throw std::runtime_error("Unexpected p-code for Z80 LD BC,nn");
    } else if (opcode == 0xc3 && op.code == Branch) {
        if (op.first.space != Space::Memory || op.first.offset != immediate)
            throw std::runtime_error("Unexpected p-code for Z80 JP nn");
        op.code = BranchIndirect;
    } else {
        throw std::runtime_error("Unsupported Z80 word-immediate opcode");
    }
    op.first = {.local = memory.data() + address + 1, .space = Space::Local, .width = 2};
    instruction.signature = opcode;
    instruction.signatureMask = 0xff;
    instruction.compiled = nullptr;
    codeAt[address] = index;
}

void PcodeCpu::addZ80Call(std::uint16_t address, std::uint16_t target) {
    if (!little || address >= memory.size() - 2) throw std::runtime_error("Invalid Z80 CALL address");
    const auto signature = 0xcdu | (std::uint64_t{target} << 8);
    for (auto index = codeAt[address]; index != noCode; index = code[index].nextVersion)
        if (code[index].length == 3 && code[index].signature == signature) return;

    // A program overlay can replace a boot CALL operand. The runtime
    // dictionary may contain only the later variant.
    Instruction instruction{};
    instruction.bytes[0] = 0xcd;
    instruction.bytes[1] = static_cast<std::uint8_t>(target);
    instruction.bytes[2] = static_cast<std::uint8_t>(target >> 8);
    instruction.opBegin = static_cast<std::uint32_t>(operations.size());
    instruction.nextVersion = codeAt[address];
    instruction.opCount = 3;
    instruction.length = 3;
    instruction.signature = signature;
    instruction.signatureMask = 0xffffffu;
    codeAt[address] = static_cast<std::uint32_t>(code.size());
    code.push_back(instruction);
    const Operand stack{.local = registers.data() + names[sp].offset, .space = Space::Local, .width = 2};
    const Operand two{.offset = 2, .space = Space::Constant, .width = 2};
    const Operand space{.offset = memorySpace, .space = Space::Constant, .width = 4};
    const Operand resume{.offset = static_cast<std::uint16_t>(address + 3), .space = Space::Constant, .width = 2};
    const Operand destination{.offset = target, .space = Space::Memory, .width = 2};
    operations.push_back({stack, stack, two, {}, Subtract, 0, 0});
    operations.push_back({{}, space, stack, resume, Store, 0, 0});
    operations.push_back({{}, destination, {}, {}, Call, 0, 0});
}

void PcodeCpu::addZ80BootWord(std::uint16_t address, std::uint8_t opcode, std::uint16_t target) {
    if (!little || address >= memory.size() - 2 || (opcode != 0x32 && opcode != 0xc3))
        throw std::runtime_error("Invalid Z80 startup instruction");
    const auto signature = opcode | (std::uint64_t{target} << 8);
    for (auto index = codeAt[address]; index != noCode; index = code[index].nextVersion)
        if (code[index].length == 3 && code[index].signature == signature) return;

    Instruction instruction{};
    instruction.bytes[0] = opcode;
    instruction.bytes[1] = static_cast<std::uint8_t>(target);
    instruction.bytes[2] = static_cast<std::uint8_t>(target >> 8);
    instruction.opBegin = static_cast<std::uint32_t>(operations.size());
    instruction.nextVersion = codeAt[address];
    instruction.opCount = 1;
    instruction.length = 3;
    instruction.signature = signature;
    instruction.signatureMask = 0xffffffu;
    codeAt[address] = static_cast<std::uint32_t>(code.size());
    code.push_back(instruction);
    if (opcode == 0x32) {
        const Operand accumulator{.local = registers.data() + z80FlagsOffset + 1, .space = Space::Local, .width = 1};
        const Operand destination{.offset = target, .space = Space::Memory, .width = 1};
        operations.push_back({destination, accumulator, {}, {}, Copy, 0, 0});
    } else {
        const Operand destination{.offset = target, .space = Space::Memory, .width = 4};
        operations.push_back({{}, destination, {}, {}, Branch, 0, 0});
    }
}

void PcodeCpu::fail(const char* reason, std::uint32_t detail) const noexcept {
    fault.set(label.c_str(), reason, counter, detail);
}

unsigned PcodeCpu::registerIndex(std::string_view name) const {
    for (unsigned i = 0; i < names.size(); ++i)
        if (name == names[i].name) return i;
    throw std::runtime_error("Missing prepared register " + std::string(name));
}

std::uint32_t PcodeCpu::normalize(std::uint32_t address) const {
    return little ? address & 0xffffu : address;
}

bool PcodeCpu::checkAddress(std::uint32_t address, unsigned size) const {
    if (size > memory.size() || (!little && address > memory.size() - size)) {
        fail("unmapped memory", address);
        return false;
    }
    return true;
}

template<bool LE>
std::uint64_t PcodeCpu::readMemory(std::uint32_t address, unsigned size) const {
    if constexpr (LE) {
        address &= 0xffff;
        if (address + size > 0x10000) {
            std::uint64_t result = 0;
            for (unsigned i = 0; i < size; ++i)
                result |= std::uint64_t{memory[(address + i) & 0xffff]} << (8 * i);
            return result;
        }
    } else if (address > memory.size() - size) {
        fail("unmapped read", address);
        return 0;
    }
    return unpack<LE>(memory.data() + address, size);
}

template<bool LE>
std::uint64_t PcodeCpu::readProgramData(std::uint32_t address, unsigned size) const {
    if constexpr (LE) {
        address &= 0xffff;
        if (aot::dabAddress(address) || aot::dabAddress((address + size - 1) & 0xffff))
            return aot::readDab(nativeState, address, size);
    }
    return readMemory<LE>(address, size);
}

template<bool LE>
void PcodeCpu::writeMemory(std::uint32_t address, unsigned size, std::uint64_t value) {
    if constexpr (LE) {
        address &= 0xffff;
        if (address + size > 0x10000) {
            for (unsigned i = 0; i < size; ++i)
                memory[(address + i) & 0xffff] = static_cast<std::uint8_t>(value >> (8 * i));
            return;
        }
    } else if (address > memory.size() - size) {
        fail("unmapped write", address);
        return;
    }
    pack<LE>(memory.data() + address, size, value);
}

std::uint32_t PcodeCpu::value(std::uint32_t address, unsigned size) const {
    return static_cast<std::uint32_t>(little ? readMemory<true>(address, size) : readMemory<false>(address, size));
}

void PcodeCpu::put(std::uint32_t address, std::uint32_t value, unsigned size) {
    if (little) writeMemory<true>(address, size, value);
    else writeMemory<false>(address, size, value);
}

void PcodeCpu::putBytes(std::uint32_t address, std::span<const std::uint8_t> bytes) {
    if (!checkAddress(normalize(address), static_cast<unsigned>(bytes.size()))) return;
    for (auto byte : bytes) memory[normalize(address++)] = byte;
}

void PcodeCpu::copyTo(std::uint32_t destination, const PcodeCpu& src, std::uint32_t source, unsigned size) {
    if (!checkAddress(normalize(destination), size) || !src.checkAddress(src.normalize(source), size)) return;
    for (unsigned i = 0; i < size; ++i)
        memory[normalize(destination + i)] = src.memory[src.normalize(source + i)];
}

std::uint32_t PcodeCpu::reg(unsigned index) const {
    const auto& r = names[index];
    const auto* p = registers.data() + r.offset;
    return static_cast<std::uint32_t>(little ? unpack<true>(p, r.size) : unpack<false>(p, r.size));
}

void PcodeCpu::setReg(unsigned index, std::uint32_t value) {
    const auto& r = names[index];
    if (little) pack<true>(registers.data() + r.offset, r.size, value);
    else pack<false>(registers.data() + r.offset, r.size, value);
}

void PcodeCpu::jump(std::uint32_t address) {
    counter = normalize(address);
    if (little) pack<true>(registers.data() + counterRegister, counterSize, counter);
    else pack<false>(registers.data() + counterRegister, counterSize, counter);
}

void PcodeCpu::resetZ80(std::span<const std::uint8_t> firmware) {
    std::fill(memory.begin(), memory.end(), 0);
    std::fill(registers.begin(), registers.end(), 0);
    std::fill(unique.begin(), unique.end(), 0);
    putBytes(0, firmware);
    clearWrites();
    instructions = specializedInstructions = 0;
    interruptibleAt = INT64_MAX;
    jump(0);
}

void PcodeCpu::im1() {
    const auto nextSp = (reg(sp) - 2) & 0xffff;
    setReg(sp, nextSp);
    put(nextSp, pc(), 2);
    interruptibleAt = INT64_MAX;
    jump(0x0038);
}

void PcodeCpu::noteWrite(std::uint32_t address, unsigned size, std::uint64_t value) {
    const bool captured = watch == Watch::Slave ? watchedSlave(address) :
        watch == Watch::Peak ? (address == 0 || address == peakA || address == peakB) :
        watch == Watch::PitchAperture ? (address == 0xc0015 ||
            (counter >= 0x6cfc0 && counter < 0x6d376 && (address & 0xfa000) == 0x48000)) :
        watch == Watch::SlaveAperture ? (address & 0xfa000) == 0x48000 :
        watch == Watch::PrimeAperture && counter >= 0x92904 && counter < 0x92d32 &&
            (address & 0xfa000) == 0x48000;
    if (!captured) return;
    if (writeCount == writes.size()) {
        fail("too many watched writes per instruction");
        return;
    }
    writes[writeCount++] = {counter, address, static_cast<std::uint32_t>(value), size};
}

template<bool LE>
std::uint64_t PcodeCpu::read(const Operand& arg) const {
    switch (arg.space) {
    case Space::None: return 0;
    case Space::Constant: return arg.offset;
    case Space::LocalByte: return *arg.local;
    case Space::Local: return unpack<LE>(arg.local, arg.width);
    case Space::Memory:
        if (arg.width > 4) {
            fail("wide mapped read", arg.width);
            return 0;
        }
        return readProgramData<LE>(static_cast<std::uint32_t>(arg.offset), arg.width);
    default:
        fail("unmapped read space");
        return 0;
    }
}

template<bool LE>
void PcodeCpu::write(const Operand& arg, std::uint64_t value) {
    switch (arg.space) {
    case Space::LocalByte: *arg.local = static_cast<std::uint8_t>(value); break;
    case Space::Local: pack<LE>(arg.local, arg.width, value); break;
    case Space::Memory: {
        if (arg.width > 4) {
            fail("wide mapped write", arg.width);
            break;
        }
        const auto offset = static_cast<std::uint32_t>(arg.offset);
        writeMemory<LE>(offset, arg.width, value);
        noteWrite(offset, arg.width, value);
        break;
    }
    default: fail("unmapped write space");
    }
}

void PcodeCpu::divideUnsignedWordIndirect(const Instruction& instruction) {
    const auto opcode = unpack<false>(instruction.bytes.data(), 2);
    const auto dividendReg = dataRegisters[(opcode >> 9) & 7];
    const auto address = reg(addressRegisters[opcode & 7]);
    const auto divisor = value(address, 2);
    if (fault) return;
    if (divisor == 0) {
        fail("division by zero", Divide);
        return;
    }

    const auto dividend = reg(dividendReg);
    const auto quotient = dividend / divisor;
    const bool overflow = quotient > UINT16_MAX;
    setReg(cf, 0);
    setReg(vf, overflow);
    // On overflow the 68008 leaves Dn intact. N and Z are undefined in
    // that case. The firmware tests V to correct its quotient estimate.
    if (!overflow) {
        setReg(nf, (quotient & 0x8000) != 0);
        setReg(zf, quotient == 0);
        setReg(dividendReg, ((dividend % divisor) << 16) | quotient);
    }
    jump(counter + instruction.length);
}

void PcodeCpu::finishBitTest(const Instruction& instruction) {
    if (!instruction.testedBitMask) return;
    // SLEIGH 12.1.4 writes Z, H and N for Z80 BIT. Hardware also copies Z
    // into P/V and sets S when BIT 7 finds the operand's sign bit set.
    auto& flags = registers[z80FlagsOffset];
    const unsigned signAndParity = (flags & 0x40) ? 0x04 : (instruction.testedBitMask & 0x80);
    flags = (flags & ~0x84u) | signAndParity;
}

template<bool LE>
bool PcodeCpu::execute() {
    if (counter >= codeAt.size()) {
        fail("invalid instruction address");
        return false;
    }
    auto location = codeAt[counter];
    const auto matches = [&](const Instruction& insn) {
        if (insn.signatureMask && counter + 8 <= memory.size()) {
            std::uint64_t fetched;
            std::memcpy(&fetched, memory.data() + counter, sizeof(fetched));
            return ((fetched ^ insn.signature) & insn.signatureMask) == 0;
        }
        if (counter + insn.length <= memory.size())
            return std::memcmp(memory.data() + counter, insn.bytes.data(), insn.length) == 0;
        if constexpr (!LE) return false;
        for (unsigned i = 0; i < insn.length; ++i)
            if (memory[(counter + i) & 0xffff] != insn.bytes[i]) return false;
        return true;
    };
    while (location != noCode && !matches(code[location])) location = code[location].nextVersion;
    if (location == noCode) {
        fail("opcode bytes have no prepared SLEIGH translation", value(counter, 1));
        return false;
    }
    const auto& instruction = code[location];
    if constexpr (!LE) {
        if (instruction.divuIndirect) {
            divideUnsignedWordIndirect(instruction);
            return false;
        }
    }
    if (instruction.compiled) {
        const auto next = instruction.compiled->execute(nativeState);
        if (fault) return false;
        jump(next);
        ++specializedInstructions;
        if constexpr (LE) finishBitTest(instruction);
        return instruction.fixExtend;
    }
    const auto* ops = operations.data() + instruction.opBegin;
    const auto memAddress = [&](const Op& op) {
        if (op.first.space != Space::Constant || op.first.offset != memorySpace) fail("unmapped LOAD or STORE");
        auto address = static_cast<std::uint32_t>(read<LE>(op.second));
        if constexpr (LE) address &= 0xffff;
        return address;
    };
    int remaining = 512;
    for (int i = 0; i < instruction.opCount; ++i) {
        if (--remaining == 0) {
            fail("p-code instruction did not retire");
            return false;
        }
        const auto& op = ops[i];
        if ((op.localWidth == 1 && byteArithmetic(op)) ||
            (op.localWidth == 2 && localArithmetic<LE, 2>(op)) ||
            (op.localWidth == 4 && localArithmetic<LE, 4>(op))) continue;
        switch (op.code) {
        case Copy:
        case ZeroExtend:
            write<LE>(op.out, read<LE>(op.first));
            break;
        case Load: {
            const auto address = memAddress(op);
            if (op.out.width > 4) {
                fail("wide LOAD", op.out.width);
                return false;
            }
            if (fault) return false;
            const auto value = readProgramData<LE>(address, op.out.width);
            if (fault) return false;
            write<LE>(op.out, value);
            break;
        }
        case Store: {
            const auto address = memAddress(op);
            if (op.third.width > 4) {
                fail("wide STORE", op.third.width);
                return false;
            }
            const auto value = read<LE>(op.third);
            if (fault) return false;
            writeMemory<LE>(address, op.third.width, value);
            noteWrite(address, op.third.width, value);
            break;
        }
        case Cbranch:
            if (read<LE>(op.second) == 0) break;
            [[fallthrough]];
        case Branch:
        case Call:
            if (op.first.space == Space::Constant) {
                i += static_cast<int>(signedValue(op.first.offset, op.first.width)) - 1;
                if (i < -1 || i >= instruction.opCount) {
                    fail("invalid internal branch");
                    return false;
                }
                break;
            }
            if (op.first.space != Space::Memory) {
                fail("unmapped direct branch");
                return false;
            }
            jump(static_cast<std::uint32_t>(op.first.offset));
            return instruction.fixExtend;
        case BranchIndirect:
        case CallIndirect:
        case Return:
            jump(static_cast<std::uint32_t>(read<LE>(op.first)));
            return instruction.fixExtend;
        case CallOther:
            if constexpr (!LE) {
                fail("unhandled 68008 userop", op.userop);
                return false;
            }
            if (op.userop == 1) interruptibleAt = instructions + 2;
            else if (op.userop == 2) interruptibleAt = INT64_MAX;
            else if (op.userop != 3) fail("unhandled Z80 userop", op.userop);
            break;
        default:
            arithmetic<LE>(op);
        }
    }
    jump(counter + instruction.length);
    if constexpr (LE) finishBitTest(instruction);
    return instruction.fixExtend;
}

bool PcodeCpu::byteArithmetic(const Op& op) {
    const unsigned a = *op.first.local, b = *op.second.local;
    unsigned value;
    switch (op.code) {
    case Copy: case ZeroExtend: value = a; break;
    case Add: value = a + b; break;
    case Subtract: value = a - b; break;
    case TwosComplement: value = 0u - a; break;
    case Complement: value = ~a; break;
    case Xor: case BoolXor: value = a ^ b; break;
    case And: case BoolAnd: value = a & b; break;
    case Or: case BoolOr: value = a | b; break;
    case BoolNegate: value = a == 0; break;
    case Equal: value = a == b; break;
    case NotEqual: value = a != b; break;
    case Less: value = a < b; break;
    case LessEqual: value = a <= b; break;
    case SignedLess: value = static_cast<std::int8_t>(a) < static_cast<std::int8_t>(b); break;
    case SignedLessEqual: value = static_cast<std::int8_t>(a) <= static_cast<std::int8_t>(b); break;
    case Carry: value = a + b > 255; break;
    case SignedCarry: value = (~(a ^ b) & (a ^ (a + b)) & 128) != 0; break;
    case SignedBorrow: value = ((a ^ b) & (a ^ (a - b)) & 128) != 0; break;
    case Left: value = b < 8 ? a << b : 0; break;
    case Right: value = b < 8 ? a >> b : 0; break;
    case SignedRight: value = static_cast<std::int8_t>(a) >> std::min(b, 7u); break;
    default: return false;
    }
    *op.out.local = static_cast<std::uint8_t>(value);
    return true;
}

template<bool LE, unsigned Width>
bool PcodeCpu::localArithmetic(const Op& op) {
    const auto readValue = [](const Operand& operand) -> std::uint32_t {
        return operand.space == Space::Local ? unpack<LE>(operand.local, Width) : operand.offset;
    };
    const auto a = readValue(op.first), b = readValue(op.second);
    std::uint32_t value;
    switch (op.code) {
    case Copy: case ZeroExtend: value = a; break;
    case Add: value = a + b; break;
    case Subtract: value = a - b; break;
    case And: value = a & b; break;
    case Or: value = a | b; break;
    case Xor: value = a ^ b; break;
    default: return false;
    }
    pack<LE>(op.out.local, Width, value);
    return true;
}

template<bool LE>
void PcodeCpu::arithmetic(const Op& op) {
    const auto a = read<LE>(op.first);
    const auto b = read<LE>(op.second);
    const unsigned width = op.first.width;
    const unsigned bits = width * 8;
    std::uint64_t result;
    switch (op.code) {
    case SignExtend: result = signedValue(a, width); break;
    case Add: result = a + b; break;
    case Subtract: result = a - b; break;
    case Multiply: result = a * b; break;
    case Divide: case Remainder:
        if (b == 0) {
            fail("division by zero", op.code);
            return;
        }
        result = op.code == Divide ? a / b : a % b;
        break;
    case SignedDivide: case SignedRemainder: {
        const auto dividend = signedValue(a, width), divisor = signedValue(b, width);
        if (divisor == 0) {
            fail("division by zero", op.code);
            return;
        }
        if (dividend == INT64_MIN && divisor == -1) result = op.code == SignedDivide ? a : 0;
        else result = op.code == SignedDivide ? dividend / divisor : dividend % divisor;
        break;
    }
    case TwosComplement: result = 0 - a; break;
    case Complement: result = ~a; break;
    case Xor: case BoolXor: result = a ^ b; break;
    case And: case BoolAnd: result = a & b; break;
    case Or: case BoolOr: result = a | b; break;
    case BoolNegate: result = a == 0; break;
    case Equal: result = a == b; break;
    case NotEqual: result = a != b; break;
    case Less: result = a < b; break;
    case LessEqual: result = a <= b; break;
    case SignedLess: result = signedValue(a, width) < signedValue(b, width); break;
    case SignedLessEqual: result = signedValue(a, width) <= signedValue(b, width); break;
    case Carry: result = ((a + b) & mask(width)) < a; break;
    case SignedCarry: result = signedValue(~(a ^ b) & (a ^ (a + b)), width) < 0; break;
    case SignedBorrow: result = signedValue((a ^ b) & (a ^ (a - b)), width) < 0; break;
    case Left: result = b < bits ? a << b : 0; break;
    case Right: result = b < bits ? a >> b : 0; break;
    case SignedRight: result = signedValue(a, width) >> std::min<std::uint64_t>(b, bits - 1); break;
    case Piece: result = (a << (op.second.width * 8 & 63)) | b; break;
    case Subpiece: result = a >> (8 * b & 63); break;
    case Popcount: result = std::popcount(a); break;
    case LeadingZeros: result = std::countl_zero(a) - (64 - bits); break;
    default:
        fail("unsupported p-code operation", op.code);
        return;
    }
    write<LE>(op.out, result);
}

unsigned PcodeCpu::runHostArithmetic(unsigned instructionLimit) {
    // The caller enters without a pending board intervention. A jump outside
    // this ROM range returns to dispatch before the destination executes.
    auto* const pcRegister = registers.data() + counterRegister;
    unsigned retired = 0;
    while (retired < instructionLimit && inHostArithmetic()) {
        const auto& op = (*hostArithmetic)[(counter - arithmeticBegin) / 2];
        std::uint64_t fetched;
        std::memcpy(&fetched, memory.data() + counter, sizeof(fetched));
        if (!(counter & 1) && op.execute && ((fetched ^ op.signature) & op.mask) == 0) {
            if (counter < visits.size()) ++visits[counter];
            const auto next = op.execute(nativeState);
            if (fault) break;
            counter = next;
            aot::put<4>(pcRegister, next);
            ++instructions;
            ++specializedInstructions;
        } else if (!step()) {
            break;
        }
        ++retired;
    }
    return retired;
}

bool PcodeCpu::step() {
    if (fault) return false;
    if (!visits.empty() && counter < visits.size()) ++visits[counter];
    const bool fixExtend = little ? execute<true>() : execute<false>();
    if (little) nativeState.dabAddress = UINT32_MAX;
    if (fault) return false;
    ++instructions;
    // Same M68k ADDX flag correction as the reference Ghidra driver.
    if (fixExtend) setReg(xf, reg(cf));
    return true;
}

} // namespace lex480
