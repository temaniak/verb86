#include "hsp_api.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <type_traits>

namespace {

constexpr unsigned words = 80;
constexpr std::uint32_t addressMask = 0xffff;
constexpr unsigned pageWords = 64;
constexpr unsigned damPages = (addressMask + 1) / pageWords;
constexpr std::uint32_t sampleMask = 0x3ffff;
constexpr std::uint32_t unknownBit = 1u << 31;
constexpr std::int32_t signBit = 0x20000;

enum class Operation : std::uint8_t { Unity = 1, SingleMultiply, First, Last, Middle };
enum class MemoryCycle : std::uint8_t { Read = 1, Input, Write, Transfer };
enum Flag : std::uint8_t {
    SourceIsAccumulator = 1, TransferClock = 2, Negate = 4, Accumulate = 8,
    WetRead = 16, WetWrite = 32, Capture = 64, WetPassiveRead = 128,
};
enum Failure : std::uint32_t {
    MissingFirst = 1, TwoDrivers, NoDriver, WetReadAddress, WetWriteAddress, InputCodeRange,
    UndrivenWetOutput, RepeatedMiddle,
};

struct Slot {
    std::uint16_t delay;
    std::uint16_t digit;
    std::uint8_t slave;
    Operation operation;
    std::uint8_t ra;
    std::uint8_t wa;
    std::uint8_t flags;
    std::uint8_t shift;
    MemoryCycle memory;
    std::uint8_t wetAddress;
};
static_assert(sizeof(Slot) == 12);

// U106 and U107 share WET address/control. Both ARUs can receive one
// source from that bus when the latches select the same read and neither
// side drives WET data.
bool sameWetRead(const Slot& left, const Slot& right) {
    constexpr unsigned io = WetRead | WetWrite;
    return (left.flags & io) == WetRead && (right.flags & io) == WetRead &&
        left.memory == MemoryCycle::Input && right.memory == MemoryCycle::Input &&
        left.wetAddress == right.wetAddress;
}

struct FeedbackWord {
    std::array<Slot, 2> slots{};
    unsigned captures = 0;
};

#include "hsp_decode.hpp"

std::int32_t signedCode(std::uint32_t code) {
    // Bits above the physical 18-bit bus are irrelevant to the ARU input.
    return static_cast<std::int32_t>(code << 14) >> 14;
}

Word unpackWord(std::uint64_t word) {
    return {static_cast<std::uint16_t>(word), static_cast<std::uint8_t>(word >> 16),
            static_cast<std::uint8_t>(word >> 24), static_cast<std::uint8_t>(word >> 32),
            static_cast<std::uint8_t>(word >> 40)};
}

struct DabLatch {
    int byte = -1;

    void capture(std::uint32_t code, bool known) {
        // Sheets 6–9: board DAB[19:2] is ARU DAB[17:0]. U54/U53
        // connect board DAB[11:4] to their byte-wide Z80 data buses.
        byte = known ? static_cast<int>((code >> 2) & 255) : -1;
    }
};

struct Aru {
    // The DAB signal retains its known bit all the way through DAM, WET
    // and the register file. Decode the signed value only for arithmetic.
    std::array<std::uint32_t, 4> registers{};
    std::int32_t accumulator = 0;
    std::uint32_t transfer = 0;
    std::uint32_t pendingDab = 0;
    std::int32_t operand = 0;
    std::int32_t widePartial = 0;
    std::uint16_t lowDigit = 0;
    bool hasFirst = false, hasMiddle = false;
    bool accumulatorKnown = true, operandKnown = true, partialKnown = true;

    void finishProduct(const Slot& slot, std::int32_t numerator, unsigned shift, std::int32_t addend) {
        const auto product = ((slot.flags & Negate) ? -numerator : numerator) >> shift;
        const auto result = (slot.flags & Accumulate) ? product + addend : product;
        accumulator = std::clamp(result, -signBit, signBit - 1);
    }

    template<bool TrackUnknown>
    std::uint32_t execute(const Slot& slot, bool holdWideOperand) {
        registers[slot.wa] = pendingDab;
        if (slot.flags & TransferClock) {
            transfer = static_cast<std::uint32_t>(accumulator) & sampleMask;
            if constexpr (TrackUnknown) transfer |= accumulatorKnown ? 0u : unknownBit;
        }
        const auto operandCode = registers[slot.ra];
        const auto registerKnown = (operandCode & unknownBit) == 0;
        const auto source = (slot.flags & SourceIsAccumulator) ? accumulator : signedCode(operandCode);
        const auto sourceKnown = (slot.flags & SourceIsAccumulator) ? accumulatorKnown : registerKnown;
        switch (slot.operation) {
        case Operation::Unity:
            accumulator = source;
            if constexpr (TrackUnknown) accumulatorKnown = sourceKnown;
            break;
        case Operation::SingleMultiply:
            finishProduct(slot, signedCode(operandCode) * slot.digit, slot.shift, accumulator);
            if constexpr (TrackUnknown) accumulatorKnown = (!slot.digit || registerKnown) &&
                (!(slot.flags & Accumulate) || accumulatorKnown);
            break;
        case Operation::First:
            operand = source;
            if constexpr (TrackUnknown) operandKnown = sourceKnown;
            lowDigit = slot.digit;
            hasFirst = true;
            hasMiddle = false;
            break;
        case Operation::Middle:
            if (!hasFirst) return MissingFirst;
            if (hasMiddle) return RepeatedMiddle;
            if (holdWideOperand) {
                // The Mastering filters keep the multiplicand across the
                // coefficient reload. U80 still selects the final addend.
                widePartial = operand * (lowDigit + (slot.digit << 5));
                if constexpr (TrackUnknown) partialKnown = operandKnown || (!lowDigit && !slot.digit);
                hasMiddle = true;
                break;
            }
            widePartial = operand * lowDigit + source * (slot.digit << 5);
            if constexpr (TrackUnknown)
                partialKnown = (operandKnown || !lowDigit) && (sourceKnown || !slot.digit);
            operand = source;
            if constexpr (TrackUnknown) operandKnown = sourceKnown;
            hasMiddle = true;
            break;
        case Operation::Last:
            if (!hasFirst) return MissingFirst;
            if (hasMiddle) {
                finishProduct(slot, widePartial + operand * (slot.digit << 4), slot.shift + 4, source);
                if constexpr (TrackUnknown) accumulatorKnown = partialKnown && (operandKnown || !slot.digit) &&
                    (!(slot.flags & Accumulate) || sourceKnown);
            } else {
                const auto gain = lowDigit | slot.digit;
                finishProduct(slot, operand * gain, slot.shift, source);
                if constexpr (TrackUnknown) accumulatorKnown = (operandKnown || !gain) &&
                    (!(slot.flags & Accumulate) || sourceKnown);
            }
            hasFirst = false;
            break;
        }
        return 0;
    }
};

struct Board {
    std::array<Slot, 2 * words> slots{};
    std::array<Aru, 2> aru{};
    // Bits 17:0 hold the sample code. The top bit records an unknown input.
    std::array<std::array<std::uint32_t, addressMask + 1>, 2> dam{};
    std::array<std::uint32_t, 2> wetLatches{};
    std::array<std::uint32_t, 4> wetOutputs{};
    std::array<std::bitset<damPages>, 2> clearedPages{};
    std::uint32_t position = 0;
    std::uint32_t xregOut = 0;
    bool installed = false;
    bool carryPromState = false;
    bool holdWideOperand = false;
    PromData prom;
    std::array<Seed, 2> nextSeed{};
    std::array<StreamDecoder, 2> stream{};
    std::array<DabLatch, 2> dab{};
    bool streamPrimed = false;
#ifdef LEX480_HALL_PAGE_SEAM
    unsigned pageEdges = 0;
    struct CachedSlot {
        StreamDecoder input{}, output{};
        std::uint64_t following = 0, inputSerial = 0, outputSerial = 0;
        Slot decoded{};
        bool pageSeam = false;
    };
    struct DecodeCache {
        std::array<CachedSlot, words> slots{};
        std::uint64_t serial = 0;
    };
    std::array<DecodeCache, 2> decodeCache{};
    struct PairedFetch {
        std::array<std::uint64_t, 2> fetched{}, inputSerials{}, outputSerials{};
        unsigned edges = 0;
        FeedbackWord word{};
    };
    std::array<PairedFetch, words> paired{};
    std::array<std::uint64_t, 2> decoderSerials{};
    unsigned priorSlot = words;
#endif
    // Keep the frame-plan storage after the word-clock state used by Large Hall.
    std::array<PagePlan, 2> pagePlans{};

    void captureDab(unsigned slave, std::int32_t* captured) {
        const auto signal = aru[slave].pendingDab;
        const auto code = signal & sampleMask;
        const auto known = (signal & unknownBit) == 0;
        dab[slave].capture(code, known);
        if (captured) captured[slave] = known ? static_cast<std::int32_t>(code) : -2;
    }

    void install(const Slot* plan) {
        std::copy_n(plan, slots.size(), slots.begin());
        if (!installed) {
            for (unsigned index = 0; index < 2; ++index)
                aru[slots[index].slave].hasFirst = slots[index].operation == Operation::Last;
            installed = true;
        }
    }

    // A program change invalidates both delay banks at once. Materialize
    // a cleared page only on its next write (256 bytes per page).
    void beginWrite(unsigned slave, unsigned page) noexcept {
        if (clearedPages[slave][page]) {
            std::fill_n(dam[slave].data() + page * pageWords, pageWords, 0u);
            clearedPages[slave].reset(page);
        }
    }

    template<bool TrackUnknown = false>
    std::uint32_t runSlot(const Slot& slot, const std::uint32_t* input, std::uint32_t xregIn = 0) {
        const auto slave = slot.slave;
        auto& unit = aru[slave];
        if (const auto reason = unit.execute<TrackUnknown>(slot, holdWideOperand))
            return reason;

        const auto address = (position - slot.delay) & addressMask;
        const auto page = address / pageWords;
        std::uint32_t dab = unit.transfer;
        switch (slot.memory) {
        case MemoryCycle::Read: {
            dab = clearedPages[slave][page] ? 0u : dam[slave][address];
            if constexpr (!TrackUnknown) dab &= sampleMask;
            break;
        }
        case MemoryCycle::Write: {
            beginWrite(slave, page);
            auto& cell = dam[slave][address];
            if constexpr (TrackUnknown)
                cell = dab;
            else
                cell = dab | (cell & unknownBit);
            break;
        }
        case MemoryCycle::Input:
        case MemoryCycle::Transfer:
            break;
        }

        if (slot.flags & WetRead) {
            if (slot.memory != MemoryCycle::Input)
                return TwoDrivers;
            const auto select = slot.wetAddress;
            if (select >= 0x10 && select <= 0x11) {
                dab = wetLatches[select - 0x10];
            } else if (select >= 0x1c && select <= 0x1d) {
                dab = input[select - 0x1c];
            } else if (select == 0x1f) {
                dab = xregIn;
            } else {
                return WetReadAddress;
            }
        } else if (slot.memory == MemoryCycle::Input) {
            if constexpr (!TrackUnknown) return NoDriver;
            // A disabled input is electrically unspecified. Carry that
            // dependency until replaced, or reject it at an observable port.
            dab = unknownBit;
        }

        if (slot.flags & WetWrite) {
            const auto select = slot.wetAddress;
            if (select >= 0x18 && select <= 0x1b) {
                wetOutputs[select - 0x18] = wetLatches[slave];
            } else if (select == 0x1e) {
                xregOut = wetLatches[slave] & sampleMask;
            } else {
                return WetWriteAddress;
            }
        } else if (slot.flags & Capture) {
            wetLatches[slave] = dab;
        }

        unit.pendingDab = dab;
        return 0;
    }
};

} // namespace

struct Lex480Hsp : Board {};

extern "C" {

Lex480Hsp* lex480_hsp_create() {
    return new (std::nothrow) Lex480Hsp;
}

void lex480_hsp_destroy(Lex480Hsp* board) {
    delete board;
}

void lex480_hsp_hold_wide_operand(Lex480Hsp* board) noexcept {
    board->holdWideOperand = true;
}

#ifdef LEX480_HALL_SIZE_CONTROL
void lex480_hsp_discard_sweep_input(Lex480Hsp* board, unsigned slave) noexcept {
    // The AU discards the old wet signal during a warm Size change. At this
    // point the guest's DAM fill is running with a held transfer value.
    // Leave the fill, multiply phase, converter latches and clocks running.
    auto& alu = board->aru[slave];
    alu.accumulator = 0;
    alu.accumulatorKnown = true;
    alu.pendingDab = 0;
    alu.transfer = 0;
    alu.registers.fill(0);
}
#endif

void lex480_hsp_clear_audio(Lex480Hsp* board) noexcept {
    for (auto& bank : board->clearedPages) bank.set();
    for (auto& alu : board->aru) {
        // A multiply can span the last and first slots of a sample. Keep
        // its instruction phase and coefficient, while clearing audio operands.
        Aru silent;
        silent.hasFirst = alu.hasFirst;
        silent.hasMiddle = alu.hasMiddle;
        silent.lowDigit = alu.lowDigit;
        alu = silent;
    }
    board->wetLatches.fill(0);
    board->wetOutputs.fill(0);
    board->xregOut = 0;
    for (auto& latch : board->dab) latch.byte = 0;
}

void lex480_hsp_set_proms(Lex480Hsp* board, const std::uint8_t* wcs0, const std::uint8_t* wcs1,
                         const std::uint16_t* rows, const std::uint16_t* candidates, bool extend) {
    board->prom.seeds = {steadySeed(loadPage(wcs0)), steadySeed(loadPage(wcs1))};
    std::copy_n(rows, board->prom.rows.size(), board->prom.rows.begin());
    std::copy_n(candidates, board->prom.candidates.size(), board->prom.candidates.begin());
    board->prom.extend = extend;
    for (auto& plan : board->pagePlans) plan.valid = false;
#ifdef LEX480_HALL_PAGE_SEAM
    for (auto& cache : board->decodeCache) {
        for (auto& slot : cache.slots) slot.outputSerial = 0;
    }
    board->priorSlot = words;
    board->decoderSerials = {};
    for (auto& pair : board->paired) pair.outputSerials = {};
#endif
}

void lex480_hsp_prom_usage(const Lex480Hsp* board, std::uint16_t* rows, std::uint8_t* used) {
    std::copy(board->prom.rows.begin(), board->prom.rows.end(), rows);
    std::copy(board->prom.used.begin(), board->prom.used.end(), used);
}

void lex480_hsp_carry_prom_state(Lex480Hsp* board) { board->carryPromState = true; }

bool lex480_hsp_plan_repeats(const Lex480Hsp* board) { return board->prom.seeds == board->nextSeed; }

bool lex480_hsp_prepare(Lex480Hsp* board, const std::uint8_t* prev0, const std::uint8_t* prev1,
                       const std::uint8_t* page0, const std::uint8_t* page1,
                       const std::uint8_t* next0, const std::uint8_t* next1, HspDecodeError* error) {
    const std::array previous{loadPage(prev0), loadPage(prev1)};
    const std::array current{loadPage(page0), loadPage(page1)};
    const std::array following{loadPage(next0), loadPage(next1)};
    auto& prom = board->prom;
    if (prom.extend) {
        for (unsigned slave = 0; slave < 2; ++slave) {
            const auto& plan = board->pagePlans[slave];
            // These passes only fill absent PROM rows from immutable candidates.
            // A successful plan has already visited both of its steady pages.
            const auto& page = current[slave];
            const auto& next = following[slave];
            if ((!plan.visited(page) && !prom.addReachable(page)) ||
                (!samePage(next, page) && !plan.visited(next) && !prom.addReachable(next))) {
                *error = {0, slave, 0, 0, 0, MissingCoefficientLatch};
                return false;
            }
        }
    }
    for (unsigned slave = 0; slave < 2; ++slave) {
        if (!decodePage(prom, previous[slave], current[slave], following[slave], slave, board->pagePlans[slave],
                        *error, board->nextSeed[slave], board->carryPromState))
            return false;
    }
    std::array<Slot, 2 * words> ordered;
    for (unsigned pc = 0; pc < words; ++pc) {
        const auto left = board->pagePlans[0].slots[pc], right = board->pagePlans[1].slots[pc];
        const bool rightOwns = (right.flags & (WetRead | WetWrite)) != 0;
        if (rightOwns && (left.flags & (WetRead | WetWrite)) && !sameWetRead(left, right)) {
            *error = {pc, 0, 0, 0, 0, WetContention};
            return false;
        }
        ordered[2 * pc] = rightOwns ? right : left;
        ordered[2 * pc + 1] = rightOwns ? left : right;
    }
    board->install(ordered.data());
    return true;
}

bool lex480_hsp_render(Lex480Hsp* board, const std::uint32_t* input, std::int32_t* output,
                      std::uint32_t frames, HspRenderError* error) {
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        if ((input[0] | input[1]) & ~sampleMask) {
            *error = {frame, 0, 0, InputCodeRange};
            return false;
        }
        for (std::size_t index = 0; index < board->slots.size(); ++index) {
            const auto& slot = board->slots[index];
            if (const auto reason = board->runSlot(slot, input)) {
                *error = {frame, static_cast<std::uint32_t>(index / 2), slot.slave, reason};
                return false;
            }
        }
        if (board->carryPromState) board->prom.seeds = board->nextSeed;
        board->position = (board->position + 1) & addressMask;
        *output++ = signedCode(board->wetOutputs[0]);
        *output++ = signedCode(board->wetOutputs[1]);
        input += 2;
    }
    return true;
}

bool lex480_hsp_begin_feedback(Lex480Hsp* board, const std::uint8_t* prev0, const std::uint8_t* prev1,
                               HspDecodeError* error) {
#ifdef LEX480_HALL_PAGE_SEAM
    board->priorSlot = words;
    board->decoderSerials = {};
#endif
    for (unsigned slave = 0; slave < 2; ++slave) {
        auto previous = loadPage(slave == 0 ? prev0 : prev1);
        if (!board->stream[slave].start(previous, board->prom.seeds[slave])) {
            *error = {0, slave, 0, 0, 0, MissingCoefficientLatch};
            return false;
        }
    }
    return true;
}

#ifdef LEX480_HALL_PAGE_SEAM
void lex480_hsp_probe_page_edges(Lex480Hsp* board, unsigned mask) { board->pageEdges = mask; }
#endif

// Keep a PROM cache miss out of the word-clock hot loop's stack frame.
[[gnu::noinline]] static bool decodeFeedbackWord(Lex480Hsp* board, const std::uint64_t* fetched, unsigned index,
                               FeedbackWord& word, std::int32_t* captured, HspDecodeError* decodeError) {
    auto& slots = word.slots;
    word.captures = 0;
    for (unsigned slave = 0; slave < 2; ++slave) {
#ifdef LEX480_HALL_PAGE_SEAM
        auto& cache = board->decodeCache[slave];
        const auto& pipeline = board->priorSlot < words ? cache.slots[board->priorSlot].output : board->stream[slave];
        const auto inputSerial = board->decoderSerials[slave];
#else
        auto& pipeline = board->stream[slave];
#endif
        // U82/U117 raise SLVWRT/ at D while the preceding DAB has settled.
        // This is the word-level phase of the fixture. The first prior bus
        // value is unknown until at least one slot has actually run.
        if (!(pipeline.before.io & 0x20) && (pipeline.current.io & 0x20)) {
            word.captures |= 1u << slave;
            if (board->installed) board->captureDab(slave, captured);
        }
#ifdef LEX480_HALL_PAGE_SEAM
        const bool pageSeam = (board->pageEdges & (1u << slave)) != 0;
        auto& cached = cache.slots[index];
        if (cached.outputSerial && cached.pageSeam == pageSeam && cached.following == fetched[slave] &&
            ((inputSerial && cached.inputSerial == inputSerial) || cached.input == pipeline)) {
            cached.inputSerial = inputSerial;
            slots[slave] = cached.decoded;
        } else {
            cached.input = pipeline;
            cached.output = pipeline;
            if (!cached.output.decode(board->prom, unpackWord(fetched[slave]), slave, index, slots[slave], *decodeError, pageSeam)) return false;
            cached.inputSerial = inputSerial;
            cached.outputSerial = ++cache.serial;
            cached.following = fetched[slave];
            cached.pageSeam = pageSeam;
            cached.decoded = slots[slave];
        }
        // The serial identifies this exact decoder output until the entry is
        // replaced. Audio registers, DAB, WET and RAM still advance every tick.
#else
        if (!pipeline.decode(board->prom, unpackWord(fetched[slave]), slave, index, slots[slave], *decodeError)) return false;
#endif
    }
    // IORD/ opens the local WET-to-DAB buffers. With OP/ inactive this
    // HSP supplies no address of its own. Sample the source addressed by
    // the other HSP on the same word, if it is driving a read.
    for (unsigned slave = 0; slave < 2; ++slave) {
        auto& receiver = slots[slave];
        const auto& driver = slots[1 - slave];
        if ((receiver.flags & WetPassiveRead) && (driver.flags & WetRead)) {
            receiver.flags |= WetRead;
            receiver.wetAddress = driver.wetAddress;
        }
    }
    if (slots[1].flags & (WetRead | WetWrite)) {
        if ((slots[0].flags & (WetRead | WetWrite)) && !sameWetRead(slots[0], slots[1])) {
            *decodeError = {index, 0, 0, 0, 0, WetContention};
            return false;
        }
        std::swap(slots[0], slots[1]);
    }
    return true;
}

bool lex480_hsp_feedback_word(Lex480Hsp* board, const std::uint64_t* fetched, unsigned index,
                              const std::uint32_t* input, std::uint32_t xregIn, std::int32_t* output, std::int32_t* captured,
                              HspDecodeError* decodeError, HspRenderError* renderError) {
    if (!board->streamPrimed) {
        for (unsigned slave = 0; slave < 2; ++slave) board->stream[slave].current = unpackWord(fetched[slave]);
        board->streamPrimed = true;
        return true;
    }
    if ((input[0] | input[1]) & ~sampleMask) {
        *renderError = {0, index, 0, InputCodeRange};
        return false;
    }
#ifdef LEX480_HALL_PAGE_SEAM
    auto& pair = board->paired[index];
    auto& word = pair.word;
    const std::array sources{fetched[0], fetched[1]};
    // Both PROM decoder inputs and both newly fetched WCS words must match.
    // The pair only caches control signals. Each DAB edge samples the live bus.
    if (board->priorSlot < words && pair.outputSerials[0] && pair.inputSerials == board->decoderSerials &&
        pair.edges == board->pageEdges && pair.fetched == sources) {
        if (word.captures & 1) board->captureDab(0, captured);
        if (word.captures & 2) board->captureDab(1, captured);
    } else {
        if (!decodeFeedbackWord(board, fetched, index, word, captured, decodeError)) return false;
        pair.inputSerials = board->decoderSerials;
        pair.outputSerials = {board->decodeCache[0].slots[index].outputSerial,
                              board->decodeCache[1].slots[index].outputSerial};
        pair.edges = board->pageEdges;
        pair.fetched = sources;
    }
    board->decoderSerials = pair.outputSerials;
    board->priorSlot = index;
#else
    FeedbackWord word;
    if (!decodeFeedbackWord(board, fetched, index, word, captured, decodeError)) return false;
#endif
    if (!board->installed) {
        for (const auto& slot : word.slots) board->aru[slot.slave].hasFirst = slot.operation == Operation::Last;
        board->installed = true;
    }
    for (const auto& slot : word.slots) {
        if (const auto reason = board->runSlot<true>(slot, input, xregIn)) {
            *renderError = {0, index, slot.slave, reason};
            return false;
        }
    }
#ifdef LEX480_HALL_SIZE_CONTROL
    // The local 1.4.2 word-clock model increments DAM before the final
    // recirculation read. DAC capture still takes place at the frame boundary.
    constexpr unsigned counterEdge = 77;
#else
    constexpr unsigned counterEdge = words - 1;
#endif
    if (index == counterEdge) board->position = (board->position + 1) & addressMask;
    if (index == words - 1) {
        if ((board->wetOutputs[0] | board->wetOutputs[1]) & unknownBit) {
            *renderError = {0, index, 0, UndrivenWetOutput};
            return false;
        }
        output[0] = signedCode(board->wetOutputs[0]);
        output[1] = signedCode(board->wetOutputs[1]);
    }
    return true;
}

int lex480_hsp_dab_read(const Lex480Hsp* board, unsigned slave) { return board->dab[slave].byte; }

}
