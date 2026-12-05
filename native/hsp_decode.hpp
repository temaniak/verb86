// Included by hsp.cpp after the HSP bus and ARU types.

constexpr unsigned promSize = 512;
constexpr std::uint16_t absentRow = 0xffff;

enum DecodeFailure : std::uint32_t {
    MissingCoefficientLatch = 1, UnresolvedControl, UnresolvedCoefficient, FrameSeed,
    MultiplySequence, ControlPins, ArithmeticPins, UndrivenInput, WetContention,
};

struct Word {
    std::uint16_t offset;
    std::uint8_t coefficient;
    std::uint8_t multiply;
    std::uint8_t io;
    std::uint8_t arithmetic;
    bool operator==(const Word&) const = default;

    bool loadCoefficient() const { return !(multiply & 4); }
    unsigned dp() const { return (arithmetic >> 3) & 1; }
    unsigned acc() const { return (arithmetic >> 2) & 1; }
    unsigned shortPin() const { return (multiply >> 3) & 1; }
};

using Page = std::array<Word, words>;

Page loadPage(const std::uint8_t* wcs) {
    Page result;
    for (unsigned i = 0; i < words; ++i) {
        result[i] = {static_cast<std::uint16_t>(wcs[i] | wcs[words + i] << 8),
                     wcs[2 * words + i], wcs[3 * words + i],
                     wcs[4 * words + i], wcs[5 * words + i]};
    }
    return result;
}

struct Seed {
    unsigned state;
    unsigned sc;

    bool operator==(const Seed&) const = default;
};

Seed steadySeed(const Page& page) {
    const auto& last = page.back();
    const bool single = last.dp() && page[words - 2].dp() && last.loadCoefficient();
    return {single ? 0u : 4u, 1 - last.dp()};
}

struct CoefficientPins {
    unsigned pins;
    unsigned ra;
    bool operator==(const CoefficientPins&) const = default;
};

CoefficientPins selectCoefficient(const Word& word, const Word*& held) {
    if (word.loadCoefficient()) {
        held = &word;
        return {static_cast<unsigned>(word.coefficient & 31), static_cast<unsigned>(word.multiply & 3)};
    }
    return {static_cast<unsigned>((held->coefficient >> 5) | ((held->multiply >> 3) & 24)),
            static_cast<unsigned>((held->multiply >> 4) & 3)};
}

struct Cycle {
    unsigned control;
    unsigned coefficient;
    unsigned ra;
};

Cycle cycle(const Word& word, unsigned previousDp, unsigned coefficientDp, CoefficientPins selected, bool b) {
    return {0x100u | (!b << 7) | (word.shortPin() << 6) | (word.acc() << 5) |
                 (previousDp << 4) | (word.dp() << 3),
            (coefficientDp << 8) | (selected.pins << 3), selected.ra};
}

using Cycles = std::array<Cycle, words * 4 + 1>;

bool traceCycles(const Page& previous, const Page& page, const Word& following, Cycles& cycles) {
    const auto lastLoad = std::find_if(previous.rbegin(), previous.rend(),
                                       [](const Word& word) { return word.loadCoefficient(); });
    if (lastLoad == previous.rend())
        return false;
    const auto* held = &*lastLoad;
    auto old = selectCoefficient(previous.back(), held);
    unsigned olderDp = previous[words - 2].dp();
    unsigned oldDp = previous.back().dp();
    for (unsigned i = 0; i < words; ++i) {
        const auto& word = page[i];
        const auto selected = selectCoefficient(word, held);
        cycles[4 * i] = cycle(word, oldDp, olderDp, old, true);
        std::fill_n(cycles.begin() + 4 * i + 1, 3, cycle(word, oldDp, oldDp, selected, false));
        old = selected;
        olderDp = oldDp;
        oldDp = word.dp();
    }
    cycles.back() = cycle(following, oldDp, olderDp, old, true);
    return true;
}

struct PromData {
    std::array<std::uint16_t, 2 * promSize> rows;
    std::array<std::uint16_t, 2 * promSize> candidates;
    std::array<std::uint8_t, 2 * promSize> used{};
    std::array<Seed, 2> seeds;
    bool extend = false;

    bool addReachable(const Page& page) {
        Cycles cycles;
        if (!traceCycles(page, page, page.front(), cycles))
            return false;
        auto state = steadySeed(page).state;
        for (auto it = cycles.begin(); it != cycles.end() - 1; ++it) {
            const auto control = it->control | state;
            const auto coefficient = promSize + (it->coefficient | state);
            if (rows[control] == absentRow) {
                if (candidates[control] == absentRow)
                    break;
                rows[control] = candidates[control];
            }
            if (rows[coefficient] == absentRow)
                rows[coefficient] = candidates[coefficient];
            state = (rows[control] >> 4) & 7;
        }
        return true;
    }
};

struct Pins {
    unsigned bcon;
    bool areg;
    unsigned sc;
    unsigned f;
    bool ci;
    bool operator==(const Pins&) const = default;
};

bool readPins(PromData& prom, const Cycle& bus, Seed& seed, Pins& pins, unsigned slave,
              unsigned slot, unsigned phase, bool live, HspDecodeError& error) {
    const auto ctrl = bus.control | seed.state;
    const auto coeff = bus.coefficient | seed.state;
    auto& control = prom.rows[ctrl];
    auto& coefficient = prom.rows[promSize + coeff];
    if (live && prom.extend) {
        if (control == absentRow) control = prom.candidates[ctrl];
        if (coefficient == absentRow) coefficient = prom.candidates[promSize + coeff];
    }
    if (control > 0xff || coefficient > 0xff) {
        const bool missingControl = control > 0xff;
        const auto row = missingControl ? control : coefficient;
        const unsigned mask = missingControl ? 0x7f : 0x0f;
        error = {slot, slave, phase, missingControl ? ctrl : coeff, (row >> 8) & mask,
                 missingControl ? UnresolvedControl : UnresolvedCoefficient};
        return false;
    }
    prom.used[ctrl] = prom.used[promSize + coeff] = 1;
    pins = {static_cast<unsigned>((control >> 1) & 3), (control & 8) != 0, seed.sc,
            static_cast<unsigned>(coefficient & 7), (coefficient & 8) != 0};
    seed = {static_cast<unsigned>((control >> 4) & 7), static_cast<unsigned>(control & 1)};
    return true;
}

unsigned decodeSlot(const Word& word, const Word& previous, const Word& next,
                    const Pins* pins, unsigned ra, unsigned slave, Slot& slot, bool trackUnknownBus = false,
                    bool pageSeam = false) {
    const auto memory = static_cast<MemoryCycle>((word.arithmetic >> 6) + 1);
    const bool wet = !(word.arithmetic & 0x20);
    const bool read = !(word.io & 0x80);
    const bool write = !(word.io & 0x40);
    if (memory == MemoryCycle::Input && !(wet && read) && !trackUnknownBus)
        return UndrivenInput;

    Operation operation;
    if (word.loadCoefficient() && previous.dp())
        operation = word.dp() ? Operation::SingleMultiply : Operation::First;
    else if (word.loadCoefficient() && !word.dp() && !previous.dp())
        operation = Operation::Middle;
    else if (!word.loadCoefficient() && word.dp() && !previous.dp())
        operation = Operation::Last;
    else if (pageSeam && trackUnknownBus) {
        // The first word fetched on another page need not use the normal
        // coefficient-latch convention. CLKEN/ selects the U79/U80 data
        // and RA. It does not enter U62; the real mux, PROM phases and
        // register selection have already been evaluated for this word.
        if (previous.dp()) operation = word.dp() ? Operation::SingleMultiply : Operation::First;
        else operation = word.dp() ? Operation::Last : Operation::Middle;
    }
    else
        return MultiplySequence;

    const auto& c = pins[0];
    const auto& d = pins[1];
    const auto& a = pins[2];
    const auto& b = pins[3];
    const bool last = operation == Operation::Last;
    const bool first = operation == Operation::First;
    const bool middle = operation == Operation::Middle;
    if (c.bcon != (last || middle ? 0u : 3u) || d.bcon || a.bcon || b.bcon ||
        c.sc != 1 || d.sc != word.shortPin() || a.sc != 1 || b.sc != (first || middle))
        return ControlPins;

    unsigned flags = (word.arithmetic & 0x10) ? 0u : TransferClock;
    if (wet && read) flags |= WetRead;
    if (wet && write) flags |= WetWrite;
    if (!wet && write) flags |= Capture;
    if (trackUnknownBus && !wet && read && !write && memory == MemoryCycle::Input)
        flags |= WetPassiveRead;
    if (!(operation == Operation::SingleMultiply ? a.areg : c.areg)) flags |= SourceIsAccumulator;

    unsigned gain = 0;
    unsigned shift = 8;
    if (operation == Operation::SingleMultiply) {
        if (c.ci || d.ci || a.ci || b.ci)
            return ArithmeticPins;
        if (c.f == 5 && d.f == 4 && a.f == 4 && b.f == 0) {
            operation = Operation::Unity;
        } else {
            if (((c.f | d.f | a.f) & ~4u) || (b.f & ~6u))
                return ArithmeticPins;
            gain = (c.f >> 2) | ((d.f >> 2) << 1) | ((a.f >> 2) << 2) | ((b.f >> 2) << 3);
            // Z80 0487–049c packs the sign independently of the rounded
            // magnitude. The sign-only digit is valid during a ramp to zero.
            if (!gain && b.f != 2)
                return ArithmeticPins;
            if (b.f & 2) flags |= Negate;
            if (!a.areg) flags |= Accumulate;
            shift = 4;
        }
    } else if (first) {
        if ((c.f & ~5u) || ((d.f | a.f | b.f) & ~4u) || c.ci || d.ci || a.ci || b.ci)
            return ArithmeticPins;
        gain = (c.f >> 2) | ((d.f >> 2) << 1) | ((a.f >> 2) << 2) | ((b.f >> 2) << 3) |
               ((1 ^ (c.f & 1)) << 4);
    } else if (middle) {
        if (((c.f | d.f | a.f | b.f) & ~4u) || c.ci || d.ci || a.ci || b.ci)
            return ArithmeticPins;
        gain = (c.f >> 2) | ((d.f >> 2) << 1) | ((a.f >> 2) << 2) | ((b.f >> 2) << 3);
    } else {
        if ((c.f & ~6u) || ((d.f | a.f) & ~4u) || b.f != 4 || c.ci || a.ci || b.ci)
            return ArithmeticPins;
        gain = ((1 ^ (c.f >> 2)) << 5) | ((1 ^ (d.f >> 2)) << 6) | ((1 ^ (a.f >> 2)) << 7);
        if (d.ci) flags |= Negate;
        if (c.f & 2) flags |= Accumulate;
        shift = d.sc ? 8 : 7;
    }
    slot = {static_cast<std::uint16_t>(addressMask ^ next.offset), static_cast<std::uint16_t>(gain),
            static_cast<std::uint8_t>(slave), operation, static_cast<std::uint8_t>(ra),
            static_cast<std::uint8_t>(word.arithmetic & 3), static_cast<std::uint8_t>(flags),
            static_cast<std::uint8_t>(shift), memory, static_cast<std::uint8_t>(word.io & 31)};
    return 0;
}

constexpr unsigned groupWords = 8;
constexpr unsigned groups = words / groupWords;
constexpr unsigned groupPhases = 4 * groupWords;
static_assert(words % groupWords == 0);
static_assert(std::has_unique_object_representations_v<Word> && std::has_unique_object_representations_v<Cycle>);

bool samePage(const Page& a, const Page& b) {
    return std::memcmp(a.data(), b.data(), sizeof(Page)) == 0;
}

struct PagePlan {
    struct PhaseGroup {
        std::array<Cycle, groupPhases> buses;
        Seed entry, exit;
    };
    std::array<PhaseGroup, groups> phases{};
    std::array<Pins, 4 * words + 1> pins{};
    std::array<Slot, words> slots{};
    std::array<Page, 3> pages{};
    bool valid = false, carry = false;

    bool visited(const Page& page) const {
        return valid && (samePage(page, pages[1]) || samePage(page, pages[2]));
    }
};

bool decodePage(PromData& prom, const Page& previous, const Page& page, const Page& following,
                unsigned slave, PagePlan& plan, HspDecodeError& error,
                Seed& nextSeed, bool carryState) {
    auto seed = prom.seeds[slave];
    if (plan.valid && plan.phases.front().entry == seed && plan.carry == carryState &&
        samePage(previous, plan.pages[0]) && samePage(page, plan.pages[1]) && samePage(following, plan.pages[2])) {
        nextSeed = plan.phases.back().exit;
        return true;
    }
    const bool reusable = plan.valid;
    plan.valid = false;
    Cycles cycles;
    if (!traceCycles(previous, page, following.front(), cycles)) {
        error = {0, slave, 0, 0, 0, MissingCoefficientLatch};
        return false;
    }
    std::array<bool, groups + 1> samePhases{};
    for (unsigned g = 0; g < groups; ++g) {
        const unsigned start = g * groupPhases;
        auto& group = plan.phases[g];
        // traceCycles resolves the held coefficient, RA and delayed DP pins.
        // The entry seed includes the control PROM state and its SC latch.
        samePhases[g] = reusable && group.entry == seed &&
            std::memcmp(group.buses.data(), cycles.data() + start, sizeof(group.buses)) == 0;
        if (samePhases[g]) {
            seed = group.exit;
            continue;
        }
        group.entry = seed;
        for (unsigned i = start; i < start + groupPhases; ++i)
            if (!readPins(prom, cycles[i], seed, plan.pins[i], slave, i / 4, i % 4, false, error)) return false;
        group.exit = seed;
        std::copy_n(cycles.data() + start, groupPhases, group.buses.data());
    }
    nextSeed = seed;
    if (!carryState && seed != prom.seeds[slave]) {
        error = {words, slave, 0, 0, 0, FrameSeed};
        return false;
    }
    Pins lastB;
    if (!readPins(prom, cycles.back(), seed, lastB, slave, words, 0, false, error)) return false;
    samePhases.back() = reusable && lastB == plan.pins.back();
    plan.pins.back() = lastB;

    for (unsigned g = 0; g < groups; ++g) {
        const unsigned first = g * groupWords, end = first + groupWords;
        const auto& beforeGroup = first ? page[first - 1] : previous.back();
        const auto& afterGroup = end == words ? following.front() : page[end];
        const auto& old = plan.pages[1];
        // The last multiply sees the next B phase; the MMU uses the next offset.
        if (samePhases[g] && samePhases[g+1] && beforeGroup == (first ? old[first-1] : plan.pages[0].back()) &&
            afterGroup == (end == words ? plan.pages[2].front() : old[end]) &&
            std::memcmp(page.data() + first, old.data() + first, groupWords * sizeof(Word)) == 0) continue;
        for (unsigned i = first; i < end; ++i) {
            const auto& before = i ? page[i - 1] : previous.back();
            const auto& next = i + 1 == words ? following.front() : page[i + 1];
            if (const auto reason = decodeSlot(page[i], before, next, &plan.pins[4 * i + 1],
                                               cycles[4 * i + 1].ra, slave, plan.slots[i])) {
                error = {i, slave, 1, 0, 0, reason};
                return false;
            }
        }
    }
    plan.pages = {previous, page, following};
    plan.carry = carryState;
    plan.valid = true;
    return true;
}

// Hardware MMU and the final PROM phase see the next fetched word. Only
// keep the current word and the preceding pipeline state until that fetch.
struct StreamDecoder {
    Word before{}, current{}, held{};
    CoefficientPins old{};
    unsigned olderDp = 0;
    Seed seed{};
    bool operator==(const StreamDecoder&) const = default;

    bool start(const Page& previous, Seed initial) {
        const auto lastLoad = std::find_if(previous.rbegin(), previous.rend(),
                                           [](const Word& word) { return word.loadCoefficient(); });
        if (lastLoad == previous.rend()) return false;
        held = *lastLoad;
        before = previous.back();
        const auto* latch = &held;
        old = selectCoefficient(before, latch);
        olderDp = previous[words - 2].dp();
        seed = initial;
        return true;
    }

    bool decode(PromData& prom, const Word& next, unsigned slave, unsigned index,
                Slot& slot, HspDecodeError& error, bool pageSeam = false) {
        const auto* latch = &held;
        const auto selected = selectCoefficient(current, latch);
        held = *latch;
        const auto b = cycle(current, before.dp(), olderDp, old, true);
        const auto cda = cycle(current, before.dp(), before.dp(), selected, false);
        std::array<Pins, 5> pins;
        if (!readPins(prom, b, seed, pins[0], slave, index, 0, true, error)) return false;
        for (unsigned phase = 1; phase <= 3; ++phase)
            if (!readPins(prom, cda, seed, pins[phase], slave, index, phase, true, error)) return false;
        auto lookahead = seed;
        const auto nextB = cycle(next, current.dp(), before.dp(), selected, true);
        if (!readPins(prom, nextB, lookahead, pins[4], slave, index + 1, 0, true, error)) return false;
        if (const auto reason = decodeSlot(current, before, next, pins.data() + 1, selected.ra, slave, slot, true, pageSeam)) {
            error = {index, slave, 1, 0, 0, reason};
            return false;
        }
        old = selected;
        olderDp = before.dp();
        before = current;
        current = next;
        return true;
    }
};
