#include "controller_api.hpp"
#include "ambience_controls.hpp"
#include "effects_controls.hpp"
#include "hsp_api.hpp"
#include "mastering_controls.hpp"
#include "parametric_eq_controls.hpp"
#include "pcode_cpu.hpp"
#ifdef LEX480_SMOOTH_PARAMETER_STEPS
#include "parameter_smoothing.hpp"
#endif
#include "random_hall_controls.hpp"
#include "rom_v410.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <initializer_list>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <memory>
#include <optional>
#include <stdexcept>
#ifdef LEX480_HALL_RESET_PROBE
#include <fstream>
#endif

namespace lex480 {
namespace {

constexpr unsigned words = 80;
constexpr unsigned pageBytes = 6 * words;
constexpr unsigned maxFrames = 512;
constexpr unsigned maxEdits = 16;
constexpr unsigned maxEvents = maxFrames * words;
constexpr unsigned mailbox = 0x1d00;
constexpr unsigned delay1L = 6;
constexpr unsigned firstFineDelay = 10;
constexpr unsigned firstDelayFeedback = 12;
constexpr unsigned firstDelayPan = 16;
constexpr unsigned firstDelayRolloff = 18;
constexpr unsigned delayMaster = 20;
constexpr unsigned delayWords = delayMaster + 1;
constexpr unsigned maxDelayWord = 16363;
constexpr unsigned sentinel = 0xdead0;
constexpr std::array<unsigned, 6> wcsLanes{0x4300, 0x6300, 0x4280, 0x6280, 0x4180, 0x6180};
constexpr std::array<unsigned, 2> slaveBus{0x48000, 0x4c000};

enum Event : unsigned {
    Wcs, Strobe, Unused, Im1, Reti, PeakRead, PeakDma, DuartIrq, HostRam, ParameterStart, ParameterDone,
    PageSelect, DabCapture, DabRead,
#ifdef LEX480_HALL_RESET_PROBE
    ProbePctl, ProbeBlock, ProbeAs, ProbeBusack, ProbeDma, ProbeBusRelease, ProbeIoen,
    ProbeWait, ProbePcclr, ProbeStart, ProbeIrqPending, ProbeIrqService, ProbePeakExit, ProbeFetch,
#endif
    InputPeak = 28,
};

std::uint32_t readRomBigEndian(std::span<const std::uint8_t> image, unsigned address, unsigned size) {
    if (address < rom::base || size > image.size() || address - rom::base > image.size() - size)
        throw std::runtime_error("Controller data exceeds the V4.10 ROM");
    std::uint32_t value = 0;
    for (auto byte : image.subspan(address - rom::base, size)) value = (value << 8) | byte;
    return value;
}

using Clock = std::chrono::steady_clock;
using Pages = std::array<std::array<std::uint8_t, pageBytes>, 2>;

enum class ControlFamily : std::uint8_t {
    Prepared, LargeHall = 2, TwinDelays = 3, InOut = 4, Effects = 5, RoomPlate = 6, Doppler = 0x0b,
    Pitch = 0x12, Panorama = 0x13, PrimeTime = 0x25, StereoParametricEq = 0x32, RandomHall = 0x67, Ambience = 0x68,
    Compressor = 0x69, FrequencyDistression = 0x6a, FrequencyDynamics = 0x6b, MonoParametricEq = 0x70, PinkNoise = 0x78, Binaural = 0x89
};

std::span<const std::uint8_t> factoryRecord(const rom::Images& images, unsigned program) {
    constexpr unsigned headerSize = 16;
    constexpr unsigned firstBankSlot = 0x2101e;
    if (program < 1 || program > 210) throw std::runtime_error("Invalid V4.10 factory program number");
    const auto hostRom = std::span(images.host);
    const auto slot = program - 1;
    const auto pointer = readRomBigEndian(hostRom, firstBankSlot + 0x18 * (slot / 10) + 2 * (slot % 10), 2);
    if (pointer == 0xffff) throw std::runtime_error("Empty V4.10 factory slot");
    const auto address = readRomBigEndian(hostRom, rom::base + 4 * pointer, 4);
    if (address < rom::base || address - rom::base > hostRom.size() - headerSize)
        throw std::runtime_error("Factory preset exceeds the V4.10 ROM");
    const auto words = readRomBigEndian(hostRom, address + 14, 2);
    const auto size = headerSize + 2 * words;
    if (words > 64 || size > hostRom.size() - (address - rom::base))
        throw std::runtime_error("Invalid V4.10 factory preset size");
    return hostRom.subspan(address - rom::base, size);
}

std::uint64_t nanosSince(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

std::uint64_t threadNanos() {
#ifdef _WIN32
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)) return 0;
    const auto ticks = [](FILETIME t) {
        return (std::uint64_t{t.dwHighDateTime} << 32) | t.dwLowDateTime;
    };
    return (ticks(kernel) + ticks(user)) * 100;
#else
    timespec stamp{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &stamp);
    return std::uint64_t{1000000000} * stamp.tv_sec + stamp.tv_nsec;
#endif
}

int wcsIndex(unsigned address) {
    const unsigned unselected = address & ~0x400u;
    for (unsigned lane = 0; lane < wcsLanes.size(); ++lane) {
        const auto slot = unselected - wcsLanes[lane];
        if (slot < words) return lane * words + slot;
    }
    return -1;
}

bool strobe(unsigned address) { return address >= 0x4000 && address <= 0x4003; }

constexpr unsigned z80BasicTicks(unsigned op, bool fallthrough) {
    const auto x = op >> 6, y = (op >> 3) & 7, z = op & 7;
    if (x == 0) {
        switch (z) {
        case 0: return y < 2 ? 4 : y == 3 ? 12 : fallthrough ?
            (y == 2 ? 8 : 7) : (y == 2 ? 13 : 12);
        case 1: return (y & 1) == 0 ? 10 : 11;
        case 2: return y < 4 ? 7 : y < 6 ? 16 : 13;
        case 3: return 6;
        case 4: case 5: return y == 6 ? 11 : 4;
        case 6: return y == 6 ? 10 : 7;
        default: return 4;
        }
    } else if (x == 1 && op != 0x76) {
        return y == 6 || z == 6 ? 7 : 4;
    } else if (x == 2) {
        return z == 6 ? 7 : 4;
    } else if (x == 3) {
        switch (z) {
        case 0: return fallthrough ? 5 : 11;
        case 1: return (y & 1) == 0 || y == 1 ? 10 : y == 7 ? 6 : 4;
        case 2: return 10;
        case 3:
            if (y == 0) return 10;
            if (y == 2) return 11; // OUT (n), A
            if (y == 4) return 19;
            if (y >= 5) return 4;
            break;
        case 4: return fallthrough ? 10 : 17;
        case 5:
            if ((y & 1) == 0) return 11;
            if (y == 1) return 17;
            break;
        case 6: return 7;
        case 7: return 11;
        }
    }
    return 0;
}

unsigned z80Ticks(const PcodeCpu& cpu, unsigned pc, unsigned op, unsigned next) {
    struct Timing { std::uint8_t linear, branched, length; };
    static constexpr auto timings = [] {
        std::array<Timing, 256> table{};
        for (unsigned opcode = 0; opcode < table.size(); ++opcode) {
            const auto linear = z80BasicTicks(opcode, true);
            const auto branched = z80BasicTicks(opcode, false);
            // Only JR/DJNZ, conditional RET and conditional CALL depend on
            // the next PC. Preserve the same wraparound at the Z80 boundary.
            const auto length = linear == branched ? 0u : opcode < 0x40 ? 2u : (opcode & 7) == 0 ? 1u : 3u;
            table[opcode] = {static_cast<std::uint8_t>(linear), static_cast<std::uint8_t>(branched),
                             static_cast<std::uint8_t>(length)};
        }
        return table;
    }();
    const auto timing = timings[op];
    if (timing.linear) return !timing.length || next == ((pc + timing.length) & 0xffff)
        ? timing.linear : timing.branched;

    const auto following = (pc + 1) & 0xffff;
    if (op == 0xed) {
        const auto second = cpu.value(following, 1);
        if ((second & 0xc7) == 0x43) return 20;
        if ((second & 0xc7) == 0x42) return 15;
        if (second == 0x44) return 8;
        if (second == 0x56) return 8; // IM 1 in the Z80 reset prologue.
        if (second == 0x45 || second == 0x4d) return 14;
        if (second == 0xa0 || second == 0xa8) return 16;
        if (second == 0xb0 || second == 0xb8) return next == pc ? 21 : 16;
    } else if (op == 0xcb) {
        const auto second = cpu.value(following, 1);
        return (second & 7) != 6 ? 8 : second >> 6 == 1 ? 12 : 15;
    } else if (op == 0xdd || op == 0xfd) {
        const auto second = cpu.value(following, 1);
        if (second == 0xcb) return (cpu.value(following + 2, 1) >> 6) == 1 ? 20 : 23;
        if (second == 0xe1) return 14;
        if (second == 0xe5) return 15;
        if (second == 0xe9) return 8;
        if (second == 0x21) return 14;
        if ((second & 0xcf) == 0x09) return 15; // ADD IX/IY, register pair (Zilog UM0080).
        if (second == 0x22 || second == 0x2a) return 20;
        if (second == 0x23 || second == 0x2b) return 10;
        if (second == 0x34 || second == 0x35) return 23;
        if (second == 0x36) return 19;
        if (second >> 6 == 1 && second != 0x76 && ((second & 7) == 6 || (second & 0x38) == 0x30)) return 19;
        if (second >> 6 == 2 && (second & 7) == 6) return 19;
    }
    return 0;
}

struct Slave {
    PcodeCpu cpu;
    unsigned bc, de, hl;
    unsigned active;
    unsigned requestedPage;
    std::array<std::array<std::uint64_t, words>, 2> wcs{};
    std::array<std::uint64_t, words> fetched{};
    std::array<std::uint64_t, words> streamWords{};
#ifdef LEX480_HALL_PAGE_SEAM
    std::array<unsigned char, words> streamPages{};
    unsigned priorFetchedPage = 0;
#endif
    std::uint64_t fetchTick = 0;
    bool opHigh = true;
    std::uint64_t tick = 0;
    std::uint64_t dabReadDue = 0;
    std::uint64_t irqComplete = 0;
    int irqReturn = -1;
    bool irqPending = false;
    bool waitingDab = false;
    std::array<int, 2> seenPeak{-1, -1};

    Slave(const std::filesystem::path& prepared, const char* name, RuntimeFault& fault)
        : cpu(prepared, name, true, fault), bc(cpu.registerIndex("BC")), de(cpu.registerIndex("DE")),
          hl(cpu.registerIndex("HL")), active(cpu.value(0x4000, 1) & 1), requestedPage(active) {
        cpu.setWatch(PcodeCpu::Watch::Slave);
    }

    bool interruptDone(std::uint64_t now) const { return !irqPending && irqReturn < 0 && now >= irqComplete; }

    // Single memory-source LD and ALU opcodes. The final T-state of
    // their memory read is the transaction boundary used by the board.
    std::uint64_t dabReadTick(unsigned op, unsigned absoluteSource, unsigned& address) const {
        unsigned offset = 6; // M2/T3 after the four-T-state opcode fetch.
        if (op == 0x3a) {
            address = absoluteSource;
            offset = 12; // M4/T3, after fetching the 16-bit address.
        } else if (op == 0x0a || op == 0x1a) {
            address = cpu.reg(op == 0x0a ? bc : de);
        } else if (((op & 0xc7) == 0x46 && op != 0x76) || (op & 0xc7) == 0x86) {
            address = cpu.reg(hl);
        } else {
            return UINT64_MAX;
        }
        return aot::dabAddress(address) ? tick + offset : UINT64_MAX;
    }
};

struct Pending {
    std::uint64_t frame = UINT64_MAX;
    std::bitset<2 * pageBytes> written;
    std::array<std::uint16_t, 2 * pageBytes> offsets;
    std::array<std::uint8_t, 2 * pageBytes> bytes;
    unsigned size = 0;

    bool add(std::uint64_t at, unsigned offset, unsigned value) {
        if (frame != at) {
            if (size != 0) return false;
            frame = at;
        }
        if (!written.test(offset)) {
            written.set(offset);
            offsets[size++] = static_cast<std::uint16_t>(offset);
        }
        bytes[offset] = static_cast<std::uint8_t>(value);
        return true;
    }

    void apply(std::uint64_t at, Pages& pages) {
        if (frame != at || size == 0) return;
        for (unsigned i = 0; i < size; ++i) {
            auto offset = offsets[i];
            pages[offset / pageBytes][offset % pageBytes] = bytes[offset];
        }
        size = 0;
        written.reset();
    }
};

struct AdcGates {
    std::uint64_t frame = UINT64_MAX;
    std::array<unsigned, 2> first{words, words};
    std::array<unsigned, 2> last{};

    void capture(std::uint64_t at, unsigned slot, unsigned channel) {
        if (frame != at) {
            frame = at;
            first = {words, words};
            last = {};
        }
        first[channel] = std::min(first[channel], slot);
        last[channel] = std::max(last[channel], slot);
    }
};

int adcChannel(std::uint64_t word) {
    // Both ADC addresses share the same select bits, except for the low bit.
    constexpr auto mask = std::uint64_t{0x209e} << 32;
    constexpr auto select = std::uint64_t{0x1c} << 32;
    return (word & mask) == select ? static_cast<int>((word >> 32) & 1) : -1;
}

class Controller {
public:
    Controller(const std::filesystem::path&, const std::uint16_t*, const std::uint16_t*, const rom::Images*,
               unsigned program = 0, Lex480FactoryControlMode mode = Lex480FactoryControlMode::RomLarc);
    // Decode the initial board plan without consuming input or advancing either CPU.
    bool prepareAudio() { return !fault && (dabFeedback || prepareHsp(0)); }
    void setEventTrace(bool enabled) noexcept {
#ifdef LEX480_HALL_RESET_PROBE
        enabled |= resetProbe.observeFetches;
#endif
        traceEvents = enabled;
    }
    unsigned editSpace() const noexcept { return maxEdits - queuedEdits; }
    std::uint32_t pitchReadout() const noexcept {
        if (nativeFamily == ControlFamily::Pitch) return pitchDisplay[0] | (std::uint32_t{pitchDisplay[1]} << 9);
        if (!legacyHost) return 0;
        const auto& host = *legacyHost;
        const auto step = [&host](unsigned channel) {
            return (host.value(0xbae0 + 2 * channel, 1) << 8) | host.value(0xbae4 + 2 * channel, 1);
        };
        return step(0) | (step(1) << 9);
    }
    void clearAudio() noexcept {
        lastInput.fill(0);
        peak.fill(0);
#ifdef LEX480_SMOOTH_DELAY_ADDRESSES
        delayAddressWrites = {};
#endif
#ifdef LEX480_SMOOTH_PARAMETER_STEPS
        parameterSmoothing = {};
#endif
        lex480_hsp_clear_audio(hsp.get());
    }
    int render(const std::uint32_t*, std::int32_t*, unsigned, const Lex480Edit*, unsigned, Lex480Metrics*) noexcept;
    void snapshot(int cpu, Lex480CpuState*) const;
    void promUsage(std::uint16_t* rows, std::uint8_t* used) const {
        lex480_hsp_prom_usage(hsp.get(), rows, used);
    }
    void countHost(std::span<std::uint32_t> counts) {
        if (legacyHost) legacyHost->countInstructions(counts);
    }
    void countSlave(unsigned id, std::span<std::uint32_t> counts) {
        if (id < slaves.size()) slaves[id].cpu.countInstructions(counts);
    }
    const char* errorText() const;

    std::array<Lex480Event, maxEvents> events;
    unsigned eventCount = 0;
    std::array<std::uint64_t, 2> wcsWrites{};

private:
#ifdef LEX480_HALL_RESET_PROBE
#include "hall_reset_probe_state.hpp"
#endif
    void fail(const char* reason, unsigned detail = 0) {
        fault.set("board frame", reason, static_cast<unsigned>(frames), detail);
    }
    void emit(std::uint64_t, int, Event, unsigned, unsigned, unsigned, unsigned = 1);
    void advanceWcs(unsigned id, std::uint64_t stop);
    template<bool Startup = false> void advanceSlave(unsigned, std::uint64_t stop);
    void advanceSlaves(std::uint64_t stop);
    void advance(std::uint64_t fence);
    unsigned timer(std::uint64_t deadline, const std::uint32_t* input);
    bool serviceRomPeak(std::uint64_t irq);
    std::uint64_t nextTimerTick() const noexcept { return 7665 + (191616 * irqNumber + 24) / 25; }
    void capturePeaks(const std::uint32_t* input, unsigned boundary, bool before);
    void loadPreparedHost(const std::filesystem::path&, const rom::Images*);
    void loadTwinDelays(const rom::Images&);
    unsigned delayLevel(unsigned position) const noexcept;
    unsigned delayPan(unsigned processor, unsigned position) const noexcept;
    void sendZ80(unsigned processor, std::uint8_t command, std::span<const std::uint8_t> data,
                 unsigned firstByte = 1);
    void setupZ80(unsigned processor, std::uint8_t command, std::initializer_list<std::uint8_t> data = {});
    void settleZ80(unsigned processor);
    bool editTwinDelays();
    void advanceNativeEdit();
    bool usesHallControl() const noexcept {
        return nativeFamily == ControlFamily::LargeHall || nativeFamily == ControlFamily::RoomPlate;
    }
    void loadHallControls(const rom::Images&, unsigned offset);
    void loadLargeHall(const rom::Images&);
    void loadHallFirmware(const rom::Images&);
    void loadRandomHall(const rom::Images&);
    RandomHallControls::Words randomHallWords() const noexcept;
    unsigned randomHallSize() const noexcept;
    void appendRandomHallSetup();
    void appendRandomHallRouting();
    bool editRandomHall();
    bool editLargeHall();
    bool usesSpatialControl() const noexcept {
        return nativeFamily == ControlFamily::InOut || nativeFamily == ControlFamily::Panorama ||
            nativeFamily == ControlFamily::PinkNoise || nativeFamily == ControlFamily::Binaural;
    }
    void loadSpatialControl(const rom::Images&);
    void runSpatialCommands(bool idlePass);
    void appendSpatialControl(unsigned parameter, bool startup);
    bool editSpatialControl();
    void loadZ80Program(const rom::Images&, std::array<std::pair<unsigned, unsigned>, 2> overlays,
                                std::array<unsigned, 2> programs);
    void loadDoppler(const rom::Images&);
    bool editDoppler();
    unsigned dopplerPosition(unsigned parameter) const noexcept;
    void appendDopplerPlay();
    void loadPitch(const rom::Images&);
    bool editPitch();
    unsigned pitchPosition(unsigned parameter) const noexcept;
    void appendPitchControl(unsigned parameter, bool startup);
    void appendPitchShift(unsigned channel, bool glide);
    void appendPitchSync(unsigned splice);
    void startNativePitchSync(std::uint8_t splice);
    void clockNativePitchSync();
    void appendSlaveRam(unsigned processor, std::uint16_t address, std::initializer_list<std::uint8_t> data);
    bool usesFrequencyDynamicsControl() const noexcept {
        return nativeFamily == ControlFamily::FrequencyDistression || nativeFamily == ControlFamily::FrequencyDynamics;
    }
    void loadFrequencyDynamics(const rom::Images&);
    void appendFrequencyDynamics(unsigned parameter, bool startup);
    bool editFrequencyDynamics();
    void loadCompressor(const rom::Images&);
    void appendCompressor(unsigned parameter, bool startup);
    bool editCompressor();
    void loadMastering(const rom::Images&, unsigned program);
    MasteringControls::Words masteringWords() const noexcept;
    bool editMastering();
    void loadParametricEq(const rom::Images&);
    void runEqStartupCommands();
    bool editParametricEq();
    bool applyEqCommands();
    void appendEqGain(unsigned processor, std::uint8_t opcode, std::uint8_t address,
                      std::uint8_t format, unsigned value);
    void appendEqWait(unsigned processor);
    void appendEqBand(unsigned band, bool startup);
    void appendEqLevel(bool startup);
    void appendEqBalance(bool startup);
    unsigned eqWord(unsigned index, unsigned limit) const noexcept;
    bool eqLinked() const noexcept { return masteringFamily == 0x32 && eqWord(17, 1) != 0; }
    void loadEffects(const rom::Images&);
    void appendEffects(unsigned parameter, bool startup);
    bool editEffects();
    void loadPrimeTime(const rom::Images&);
    bool editPrimeTime();
    void applyPrimeModulation(unsigned processor, bool startup);
    void appendPrimeControl(unsigned parameter, bool startup);
    unsigned primePosition(unsigned parameter) const noexcept;
    void supplyPrimeSlaveRead();
    unsigned hallPosition(unsigned parameter) const noexcept;
    void appendHallTapAddresses(bool startup);
    void appendHallMix(bool startup);
    void appendHallShape(bool startup);
    void appendHallEcho(unsigned parameter, bool startup);
    void appendHallFilter(unsigned parameter, bool startup);
    void appendHallDiffusion(bool startup);
    void appendHallMid(bool startup);
    void appendHallBass(bool startup);
    void appendHallDecay(bool startup, bool configureTaps);
    unsigned hallSizeScale() const noexcept;
    unsigned hallFeedbackTime() const noexcept;
    double hallMidCoefficient() const noexcept;
    void appendHallSetup();
    void appendStandby(unsigned firstProcessor);
    void appendHallRestart();
    void appendHallReset();
    void loadAmbience(const rom::Images&);
    bool editAmbience();
    AmbienceControls::Words ambienceWords() const noexcept;
    void appendAmbienceSetup(const AmbienceControls::Words&);
    void loadHallCommandData(unsigned processor, std::uint8_t opcode);
    void serviceSlavePeaks();
    void appendZ80(unsigned processor, std::uint8_t command, std::span<const std::uint8_t> data,
                   std::uint8_t firstByte = 1);
    void appendZ80(unsigned processor, std::uint8_t command, std::initializer_list<std::uint8_t> data,
                   std::uint8_t firstByte = 1) {
        appendZ80(processor, command, std::span(data.begin(), data.size()), firstByte);
    }
    void appendHallGain(unsigned processor, std::uint8_t opcode, std::uint8_t slot, std::uint8_t format,
                        unsigned value);
    void queueEdit(const Lex480Edit&);
#ifdef LEX480_SMOOTH_PARAMETER_STEPS
    bool smoothCoefficients(unsigned parameter) const noexcept;
#endif
    void pumpHost();
    void publishHostBus();
    bool pitchHostWait();
    void beginHost(std::uint32_t pc, std::uint32_t stack);
    void returnHost(std::uint32_t value);
    std::uint32_t argument(unsigned index) const;
    bool checkHostPc();
    bool hostBoundary();
    struct HostContext {
        std::array<std::uint32_t, 32> registers{};
        std::uint32_t pc{};
    };
    HostContext readHostContext() const;
    void restoreHostContext(const HostContext&);
    bool freezeRunnable() const;
    int activeMailbox() const;
    bool pendingHost() const;
    bool freezeServices();
    void runFreeze();
    unsigned slaveArgument();
    bool prepareHsp(std::uint64_t frame);
    unsigned audio(std::uint64_t start, const std::uint32_t*, std::int32_t*, unsigned);
    template<bool Trace> unsigned feedbackFrame(const std::uint32_t*, std::int32_t*);
    std::uint64_t feedbackFence(std::uint64_t first, std::uint64_t limit) const noexcept;
    void hspDecodeFault(std::uint64_t frame, const HspDecodeError&);
    void hspRenderFault(std::uint64_t frame, const HspRenderError&);

    RuntimeFault fault;
    mutable std::array<char, 256> error{};
    std::optional<PcodeCpu> legacyHost;
    std::array<Slave, 2> slaves;
    std::unique_ptr<Lex480Hsp, decltype(&lex480_hsp_destroy)> hsp;
    std::uint64_t cursor = 0, frames = 0, blockStart = 0, irqNumber = 0;
    std::uint32_t ticks = 0;
    unsigned hostSp{}, hostD0{}, hostA0{}, hostA2{}, hostD1{}, hostD2{}, hostD3{};
    struct FreezeTask {
        HostContext context;
        std::uint64_t wake = 0;
        std::uint64_t foregroundWake = 0;
        int slave = -1;
        bool live = false;
    } freeze;
    bool inFreeze = false;
    bool markSingleEdit = false;
    ControlFamily nativeFamily = ControlFamily::Prepared;
    std::optional<EffectsControls> effectsControls;
    std::optional<AmbienceControls> ambienceControls;
    std::optional<RandomHallControls> randomHall;
    unsigned activeAmbienceSize = 0;
    bool useRomFader = false;
    std::array<std::uint8_t, 81> delayLevelCurve{};
    std::array<std::array<std::uint16_t, 9>, 2> delayPanCurves{};
    struct HallTap {
        std::uint8_t processor, slot;
        std::uint16_t base, spread;
    };
    std::array<HallTap, 10> hallTaps{};
    unsigned hallSpreadBias = 0;
    struct HallGainRoute {
        std::uint8_t processor, slot, format, curve;
    };
    std::array<HallGainRoute, 4> hallMixRoutes{};
    std::array<HallGainRoute, 6> hallMidRoutes{};
    std::array<HallGainRoute, 2> hallBassRoutes{};
    std::array<HallGainRoute, 10> hallShapeRoutes{};
    using HallCurve = std::array<std::uint16_t, 9>;
    std::array<HallCurve, 2> hallMixCurves{};
    std::array<HallCurve, 5> hallShapeCurves{};
    struct HallEcho {
        std::uint8_t processor, slot, format, fade;
        std::uint16_t base;
    };
    std::array<HallEcho, 6> hallEchoes{};
    std::array<std::uint8_t, 27> hallEchoLevels{};
    struct HallFilter {
        std::uint8_t processor, slot, format, pair, fade;
    };
    std::array<HallFilter, 6> hallFilters{};
    struct HallDiffusionRoute {
        HallFilter filter;
        std::uint8_t scale, limit;
    };
    std::array<HallDiffusionRoute, 6> hallDiffusionRoutes{};
    unsigned hallDiffusionCount = 0;
    std::array<std::uint16_t, 64> hallReverbTimes{};
    std::array<std::uint8_t, 10> hallBassFactors{};
    struct HallDecayTap {
        std::uint8_t processor;
        std::array<std::uint8_t, 9> data;
    };
    std::array<HallDecayTap, 6> hallDecayTaps{};
    std::array<std::array<std::uint8_t, 8>, 2> hallSizeRoutes{};
    std::array<std::array<std::uint8_t, pageBytes>, 2> hallPrograms{};
    std::array<std::uint8_t, 256> hallStandby{};
    unsigned activeHallSize = 0;
    unsigned peakSubscribers = 0;
    struct Z80Command {
        enum class Action : std::uint8_t {
            Mailbox, ResetHall, StartFreeze, WaitForFreezeFilter, FreezeGate, SlaveRam, PitchSync, PitchReadout, WaitForEqFade
        };
        unsigned processor;
        std::uint8_t opcode, firstByte, size;
        std::array<std::uint8_t, 12> data;
        Action action = Action::Mailbox;
        std::uint16_t address = 0;
    };
    void writeSlaveRam(const Z80Command&, bool startup);
    void commitPitchReadout(const Z80Command&);
    bool applyPitchCommands();
    std::array<std::uint8_t, 24> pitchIntervals{};
    std::array<std::uint8_t, 16> pitchPositiveSplices{};
    std::array<std::uint8_t, 17> pitchNegativeSplices{};
    std::array<std::array<std::uint16_t, 9>, 2> pitchMix{};
    std::array<std::uint16_t, 2> pitchDisplay{}, pitchQueuedDisplay{};
    unsigned pitchSplice = 0;
    std::uint64_t pitchSyncEdge = 0;
    bool dopplerNeedsSetup = true;
    std::array<std::uint8_t, 15> dopplerTriggers{};
    struct NativeFreeze {
        enum class Phase { Finite, Entering, EnteringOneRampComplete, Complete, LeavingOneRampComplete };
        Phase phase = Phase::Finite;
        std::array<HallFilter, 4> filters{};
        std::array<HallGainRoute, 8> input{};
        std::array<HallGainRoute, 2> output{};
        std::array<Z80Command, 16> commands{};
        unsigned next = 0, count = 0;
        unsigned inputLevel = 0, inputTarget = 0, filterLevel = 0;
        std::uint64_t wake = 0, editWake = 0;
        int slave = -1;
        bool alive = false, finishAfterCommands = false, resumeThawInput = false;
    } nativeFreeze;
    void loadFreezeRoutes(const rom::Images&);
    unsigned freezeWord(unsigned index, unsigned limit) const noexcept;
    void appendFreezeOutput(unsigned gain);
    void appendFreezeCommand(unsigned processor, std::uint8_t opcode, std::initializer_list<std::uint8_t>,
                             std::uint8_t first, Z80Command::Action = Z80Command::Action::Mailbox);
    void setFreezeGate(unsigned processor, std::uint8_t value);
    void armFreezeTask();
    void enterNativeFreeze();
    void leaveNativeFreeze();
    bool nativeFreezeRunnable() const;
    void makeFreezeStep();
    void runNativeFreeze();
    std::array<Z80Command, 128> nativeCommands{};
    unsigned nextNativeCommand = 0, nativeCommandCount = 0;
#ifdef LEX480_SMOOTH_DELAY_ADDRESSES
    struct DelayAddressWrite {
        unsigned offsetWord = words;
        std::array<std::uint8_t, 2> lanes{};
    };
    std::array<DelayAddressWrite, 2> delayAddressWrites{};
#endif
#ifdef LEX480_SMOOTH_PARAMETER_STEPS
    ParameterEdits<maxFrames + 4> parameterSmoothing;
#endif
    std::vector<std::uint8_t> record;
    std::array<AdcGates, maxFrames + 4> adcGates{};
    std::array<unsigned, 2> peak{};
    std::array<Lex480Edit, maxEdits> editQueue;
    unsigned editHead = 0, queuedEdits = 0;
    Lex480Edit current{};
    bool editing = false, produced = false, haveContext = false, automation = false;
    bool dabFeedback = false;
    bool traceEvents = true;
    int waitingSlave = -1;
    bool pitchBoard = false;
    bool dopplerBoard = false;
    PcodeCpu::Watch hostBusWatch = PcodeCpu::Watch::Off;
    unsigned masteringFamily = 0;
    std::optional<MasteringControls> masteringControls;
    std::optional<ParametricEqCurves> parametricEqCurves;
    std::optional<MasteringCurves> eqLevelCurves;
    std::array<EqSettings, 4> eqSettings{};
    std::array<unsigned, 3> eqLevelGains{};
    std::uint32_t nativeXreg = 0;
    unsigned faderWords = 0;
    unsigned pitchPctl = 0;
    std::array<bool, 2> pitchSync{};
    Pages initial{}, raw{}, previous{}, last{};
    std::array<Pages, 3> context{};
    std::array<Pending, maxFrames + 4> pending{};
    std::array<std::uint32_t, 2> lastInput{};
    Lex480Metrics* profiling = nullptr;
};

Controller::Controller(const std::filesystem::path& prepared, const std::uint16_t* rows,
                       const std::uint16_t* candidates, const rom::Images* imported,
                       unsigned program, Lex480FactoryControlMode mode)
    : slaves{Slave(prepared, "z80-0", fault), Slave(prepared, "z80-1", fault)},
      hsp(lex480_hsp_create(), lex480_hsp_destroy) {
    if (!hsp) throw std::bad_alloc();
    if (program && !imported) throw std::runtime_error("Factory controller requires the V4.10 ROM");
    const auto stock = program ? factoryRecord(*imported, program) : std::span<const std::uint8_t>{};
    if (program && mode == Lex480FactoryControlMode::Native) {
        if (stock[0] != 0) throw std::runtime_error("Unsupported native V4.10 algorithm");
        nativeFamily = static_cast<ControlFamily>(stock[1]);
        record.assign(stock.begin(), stock.end());
        faderWords = (record.size() - 16) / 2;
        if (nativeFamily == ControlFamily::TwinDelays && rom::isTwinDelaysProgram(program) && faderWords == delayWords)
            loadTwinDelays(*imported);
        else if (usesHallControl())
            loadLargeHall(*imported);
        else if (nativeFamily == ControlFamily::Effects)
            loadEffects(*imported);
        else if (nativeFamily == ControlFamily::Pitch)
            loadPitch(*imported);
        else if (nativeFamily == ControlFamily::Doppler)
            loadDoppler(*imported);
        else if (nativeFamily == ControlFamily::PrimeTime)
            loadPrimeTime(*imported);
        else if (nativeFamily == ControlFamily::Ambience)
            loadAmbience(*imported);
        else if (nativeFamily == ControlFamily::RandomHall)
            loadRandomHall(*imported);
        else if (usesSpatialControl())
            loadSpatialControl(*imported);
        else if (nativeFamily == ControlFamily::Compressor)
            loadCompressor(*imported);
        else if (usesFrequencyDynamicsControl())
            loadFrequencyDynamics(*imported);
        else if ((program == 87 && nativeFamily == ControlFamily::StereoParametricEq) ||
                 (program == 89 && nativeFamily == ControlFamily::MonoParametricEq))
            loadParametricEq(*imported);
        else if ((program == 83 && stock[1] == 0x82) ||
                 ((program == 82 || (program >= 84 && program <= 86)) && stock[1] == 0x0f))
            loadMastering(*imported, program);
        else
            throw std::runtime_error("Unsupported native V4.10 algorithm");
        if (fault) throw std::runtime_error(errorText());
    } else {
        useRomFader = program != 0;
        loadPreparedHost(prepared, imported);
        if (useRomFader && !std::equal(stock.begin(), stock.end(), record.begin(), record.end()))
            throw std::runtime_error("Prepared factory program differs from the V4.10 ROM");
    }
    if (masteringFamily)
        lex480_hsp_hold_wide_operand(hsp.get());
    for (unsigned id = 0; id < slaves.size(); ++id) {
        auto& slave = slaves[id];
        auto page = initial[id].begin();
        for (unsigned lane = 0; lane < wcsLanes.size(); ++lane) {
            for (unsigned selected = 0; selected < 2; ++selected) {
                for (unsigned slot = 0; slot < words; ++slot) {
                    const auto byte = slave.cpu.value(wcsLanes[lane] + selected * 0x400 + slot, 1);
                    slave.wcs[selected][slot] |= std::uint64_t{byte} << (8 * lane);
                    if (selected == slave.active) page[slot] = static_cast<std::uint8_t>(byte);
                }
            }
            page += words;
        }
        slave.fetched = slave.wcs[slave.active];
        slave.opHigh = (slave.fetched.back() & (std::uint64_t{0x20} << 40)) != 0;
    }
    raw = previous = last = initial;
    lex480_hsp_set_proms(hsp.get(), raw[0].data(), raw[1].data(), rows, candidates, true);
    lex480_hsp_carry_prom_state(hsp.get());
    HspDecodeError detail;
    if (dabFeedback && !lex480_hsp_begin_feedback(hsp.get(), raw[0].data(), raw[1].data(), &detail))
        hspDecodeFault(0, detail);
}

void Controller::loadPreparedHost(const std::filesystem::path& prepared, const rom::Images* imported) {
    auto& host = legacyHost.emplace(prepared, "host", false, fault);
    if (host.registerNames().size() > HostContext{}.registers.size())
        throw std::runtime_error("Too many Random Hall host registers");
    hostSp = host.registerIndex("SP");
    hostD0 = host.registerIndex("D0");
    hostA0 = host.registerIndex("A0");
    hostA2 = host.registerIndex("A2");
    hostD1 = host.registerIndex("D1");
    hostD2 = host.registerIndex("D2");
    hostD3 = host.registerIndex("D3");
    PreparedFile state(prepared / "board.state", 0x4c344231);
    ticks = state.u32();
    record = state.bytes(state.u32());
    state.finish();
    if (record.size() < 16 || record.size() > 0x8000) throw std::runtime_error("Invalid prepared preset record");
    pitchBoard = record[0] == 0 && record[1] == 0x12;
    dopplerBoard = record[0] == 0 && record[1] == 0x0b;
    faderWords = (record.size() - 16) / 2;
    if (record[0] == 0 && rom::usesMasteringProms(record[1])) {
        masteringFamily = record[1];
        if (masteringFamily == 0x0f) {
            // The final three Stereo Adjust words belong to live LARC RAM.
            faderWords = 21;
        }
    }
    if (pitchBoard) {
        pitchPctl = host.value(0xc0015, 1);
        hostBusWatch = PcodeCpu::Watch::PitchAperture;
    }
    const bool parametricEq = masteringFamily == 0x32 || masteringFamily == 0x70;
    const bool frequencyDynamics = useRomFader && record[0] == 0 && (record[1] == 0x6a || record[1] == 0x6b);
    if (parametricEq || frequencyDynamics) hostBusWatch = PcodeCpu::Watch::SlaveAperture;
    if (useRomFader && record[0] == 0 && record[1] == 0x25) hostBusWatch = PcodeCpu::Watch::PrimeAperture;
    host.setWatch(hostBusWatch);
    if (imported) {
        for (const auto& chip : rom::chips)
            host.putBytes(chip.address, std::span(imported->host).subspan(chip.address - rom::base, chip.size));
        for (unsigned id = 0; id < slaves.size(); ++id) {
            auto& cpu = slaves[id].cpu;
            const auto code = std::span(imported->z80);
            for (const auto& [address, size] : rom::z80Code) {
                if (masteringFamily == 0x0f && id == 0 && address == 0) {
                    // This overlay disables the generic page-select strobe.
                    cpu.putBytes(0, code.first(0x0c));
                    cpu.putBytes(0x0f, code.subspan(0x0f, size - 0x0f));
                } else if (parametricEq && address == 0x3b) {
                    // The running Z80 loader stores its ten 8-byte descriptors
                    // in the SRAM originally occupied by this part of the ROM.
                    cpu.putBytes(address, code.subspan(address, 0x7cd - address));
                    cpu.putBytes(0x81d, code.subspan(0x81d));
                } else {
                    cpu.putBytes(address, code.subspan(address, size));
                }
            }
        }
    }
    if (dopplerBoard) {
        // The original Z80 object patches the loop counts and IM1 vector.
        for (auto& slave : slaves) slave.cpu.bindZ80ImmediateWord(0x0038);
        for (auto address : {0x100cu, 0x1031u, 0x10ceu, 0x10f2u, 0x1103u})
            slaves[0].cpu.bindZ80ImmediateWord(address);
    }
    dabFeedback = std::filesystem::exists(prepared / "dab-feedback");
#ifdef LEX480_HALL_RESET_PROBE
    loadResetProbe(prepared);
#endif
}

void Controller::emit(std::uint64_t tick, int id, Event kind, unsigned pc, unsigned address,
                      unsigned value, unsigned size) {
    const bool pageRequest = kind == Strobe && address == 0x4000;
    if (kind == Wcs || pageRequest) advanceWcs(static_cast<unsigned>(id), tick);
    if (fault) return;
    if (traceEvents) {
        if (eventCount == events.size()) {
            fail("Clock event buffer exceeded");
            return;
        }
        events[eventCount++] = {tick, id, kind, pc, address, value, size};
    }
#ifdef LEX480_HALL_RESET_PROBE
    if (resetProbe.enabled && id >= 0 && (kind == Wcs || kind == Strobe))
        resetProbe.pins[id].lastPeripheral = std::max(resetProbe.pins[id].lastPeripheral,tick);
    if (kind == Strobe && address == 0x4002) resetProbe.lastSlaveInt = tick;
    if (kind == Strobe && resetProbe.enabled && address == 0x4001) {
        // U81 was already set in the working Hall. Individual Z80 RESET/ is not SR/.
        if (value != 1) { fail("IOEN requires an unmodeled CPCC transition", value); return; }
        emit(tick, id, ProbeIoen, pc, address, value, 0);
        return;
    }
#endif
    if (kind == Strobe && !pageRequest && address != 0x4002 && address != 0x4003)
        fail("Live board strobe requires phase support", address);
    if (pageRequest) slaves[id].requestedPage = value & 1;
#ifdef LEX480_SMOOTH_PARAMETER_STEPS
    if (kind == ParameterDone) parameterSmoothing.finish(tick / words);
#endif
    if (kind != Wcs) return;
    auto& slave = slaves[id];
    const auto index = static_cast<unsigned>(wcsIndex(address));
    const auto selected = (address >> 10) & 1;
    const auto shift = 8 * (index / words);
    auto& word = slave.wcs[selected][index % words];
    word = (word & ~(std::uint64_t{255} << shift)) | (std::uint64_t{value} << shift);
#ifdef LEX480_SMOOTH_DELAY_ADDRESSES
    auto& write = delayAddressWrites[id];
    if (write.offsetWord == index % words && shift < 16 && slave.irqReturn >= 0) {
        auto& lanes = write.lanes[selected];
        lanes |= static_cast<std::uint8_t>(1u << (shift / 8));
        if (lanes == 3) {
            // The firmware offsets some Random Hall taps by a sample. Use
            // the two SRAM writes, which will become visible at the WCS fetch.
            lex480_hsp_expect_delay_address(hsp.get(), id, write.offsetWord, static_cast<std::uint16_t>(word), true);
            write = {};
        }
    }
#endif
    if (selected == slave.active) ++wcsWrites[id];
}

void Controller::advanceWcs(unsigned id, std::uint64_t stop) {
    auto& slave = slaves[id];
    while (slave.fetchTick < stop && !fault) {
        const auto tick = slave.fetchTick++;
        const auto slot = tick % words, frame = tick / words;
        const auto word = slave.wcs[slave.active][slot];
        const auto changed = word ^ slave.fetched[slot];
        const bool opHigh = (word & (std::uint64_t{0x20} << 40)) != 0;
        if (!dabFeedback) {
            const int channel = adcChannel(word);
            if (channel >= 0)
                adcGates[frame % adcGates.size()].capture(frame, static_cast<unsigned>(slot), static_cast<unsigned>(channel));
        }
        if (dabFeedback) {
            // A whole Z80 instruction can commit a future WCS write. Keep
            // the actual intervening fetches until HSP consumes them in order.
            slave.streamWords[slot] = word;
#ifdef LEX480_HALL_PAGE_SEAM
            slave.streamPages[slot] = static_cast<unsigned char>(slave.active);
#endif
        } else if (changed) {
            if (frame < blockStart || frame - blockStart >= pending.size()) {
                fail("WCS write outside the modeled fetch window", static_cast<unsigned>(slot));
                return;
            }
            for (unsigned lane = 0; lane < wcsLanes.size(); ++lane) {
                if (!((changed >> (8 * lane)) & 255)) continue;
                const auto offset = static_cast<unsigned>(id * pageBytes + lane * words + slot);
                if (!pending[frame % pending.size()].add(frame, offset, (word >> (8 * lane)) & 255)) {
                    fail("Pending WCS ring exceeded", offset);
                    return;
                }
            }
            slave.fetched[slot] = word;
        }
        // OP/ is latched at D1/ after the current word has been fetched.
        if (opHigh && !slave.opHigh && slave.active != slave.requestedPage) {
            slave.active = slave.requestedPage;
            emit(tick, static_cast<int>(id), PageSelect, 0, 0x4000, slave.active);
        }
        slave.opHigh = opHigh;
    }
}

template<bool Startup>
void Controller::advanceSlave(unsigned id, std::uint64_t stop) {
    auto& slave = slaves[id];
    auto& cpu = slave.cpu;
    while (slave.tick < stop && !fault) {
#ifdef LEX480_HALL_RESET_PROBE
        if (resetProbe.enabled && (resetProbe.pins[id].reset || resetProbe.pins[id].ack)) return;
        const auto instructionStart = slave.tick;
#endif
        if (!slave.waitingDab && slave.irqPending && cpu.instructions >= cpu.interruptibleAt) {
            const auto command = cpu.value(mailbox, 1);
            slave.irqReturn = static_cast<int>(cpu.pc());
            if constexpr (!Startup) emit(slave.tick, id, Im1, cpu.pc(), mailbox, command);
            cpu.im1();
            slave.irqPending = false;
            slave.tick += 13;
            continue;
        }
        const auto pc = cpu.pc(), op = cpu.value(pc, 1);
        const auto absoluteSource = op == 0x3a ? cpu.value(pc + 1, 2) : 0;
        if (dabFeedback) {
            unsigned address;
            const auto readTick = slave.dabReadTick(op, absoluteSource, address);
            slave.dabReadDue = 0;
            if (readTick != UINT64_MAX) {
                slave.waitingDab = readTick >= stop;
                if (slave.waitingDab) {
                    slave.dabReadDue = readTick;
                    return;
                }
                const auto byte = lex480_hsp_dab_read(hsp.get(), id);
                if (byte < 0) {
                    fault.set(id == 0 ? "z80-0 PC" : "z80-1 PC", "DABRD has no driven SLVWRT capture", pc, address);
                    return;
                }
                cpu.setDabRead(address, static_cast<std::uint8_t>(byte));
                if (traceEvents) emit(readTick, id, DabRead, pc, address, static_cast<unsigned>(byte));
            }
        }
        if (op == 0x3a) {
            const auto source = absoluteSource;
            if (source == 0x1ef0 || source == 0x1ef1) {
                const int value = cpu.value(source, 1);
                const auto channel = source - 0x1ef0;
                if (slave.seenPeak[channel] != value) {
                    emit(slave.tick, id, PeakRead, pc, source, value);
                    slave.seenPeak[channel] = value;
                }
            }
        }
        const bool reti = slave.irqReturn >= 0 && op == 0xed && cpu.value(pc + 1, 1) == 0x4d;
        // Firmware can reset SP and push a new continuation before RETI.
        const auto returnSp = reti ? cpu.stackPointer() : 0;
        const auto returnPc = reti ? cpu.value(returnSp, 2) : 0;
        if (!cpu.step()) return;
        const auto duration = z80Ticks(cpu, pc, op, cpu.pc());
        if (duration == 0) {
            fault.set(id == 0 ? "z80-0 PC" : "z80-1 PC", "No modeled opcode timing", pc, op);
            return;
        }
        slave.tick += duration;
        for (auto write : cpu.captured()) {
            for (unsigned i = 0; i < write.size; ++i) {
                const auto address = write.address + i;
                const auto kind = wcsIndex(address) >= 0 ? Wcs : strobe(address) ? Strobe : Unused;
                // Startup takes place with audio stopped. The memory writes have
                // already reached SRAM and WCS. Fetch begins on the final page.
                if constexpr (!Startup) {
                    emit(slave.tick - 3 * (write.size - i - 1), id, kind, pc, address, (write.value >> (8 * i)) & 255);
                    if (fault) return;
                }
                if (pitchBoard && pitchSync[id] && address == 0x4002) {
                    auto& host = *legacyHost;
                    const unsigned event = 0xe454u + 4u * id;
                    if (!host.value(event, 4)) host.put(event, 1, 4);
                }
                if (address == 0x4003) {
#ifdef LEX480_HALL_RESET_PROBE
                    if (resetProbe.enabled) {
                        emit(slave.tick, id, ProbeWait, pc, address, 1, 0);
                        resetProbe.pins[id].pcclr = slave.tick + words - slave.tick % words;
                    }
#endif
                    slave.tick += words - slave.tick % words;
                }
            }
        }
        cpu.clearWrites();
#ifdef LEX480_HALL_RESET_PROBE
        if (resetProbe.enabled) finishProbeInstruction(id, instructionStart, pc, op, duration);
#endif
        if (reti) {
            if (cpu.pc() != returnPc || cpu.stackPointer() != ((returnSp + 2) & 0xffff) || cpu.value(mailbox, 1) != 0) {
                fail("Z80 RETI did not pop the return address with the mailbox cleared", cpu.pc());
                return;
            }
            if constexpr (!Startup) emit(slave.tick, id, Reti, pc, mailbox, 0);
            slave.irqReturn = -1;
            slave.irqComplete = slave.tick;
#ifdef LEX480_SMOOTH_DELAY_ADDRESSES
            delayAddressWrites[id] = {};
#endif
        }
    }
}

void Controller::advanceSlaves(std::uint64_t stop) {
#ifdef LEX480_HALL_RESET_PROBE
    if (resetProbe.enabled) {
        for (unsigned id = 0; id < 2; ++id) {
            auto& at = resetProbe.pins[id].pcclr;
            if (at && at <= stop) {
                emit(at, id, ProbePcclr, 0, 0x4003, 0, 0);
                at = 0;
            }
        }
    }
#endif
    if (slaves[0].tick >= stop && slaves[1].tick >= stop) return;
    const auto start = profiling ? Clock::now() : Clock::time_point{};
    for (unsigned id = 0; id < slaves.size(); ++id) advanceSlave(id, stop);
    if (profiling) profiling->z80Nanos += nanosSince(start);
}

void Controller::advance(std::uint64_t fence) {
    while (cursor < fence && pendingHost()) {
        auto next = cursor + 1;
        const auto waitingId = activeMailbox();
        if (!dabFeedback && waitingId >= 0 && !slaves[waitingId].interruptDone(cursor)) {
            // Until the next CPU instruction or the exact RETI completion
            // tick, the old per-tick loop cannot change either board or host.
            next = std::min({fence, slaves[0].tick + 1, slaves[1].tick + 1});
            const auto& waiting = slaves[waitingId];
            if (!waiting.irqPending && waiting.irqReturn < 0)
                next = std::min(next, waiting.irqComplete);
        }
        cursor = next;
        advanceSlaves(cursor);
        if (fault) return;
        if (waitingId < 0 || slaves[waitingId].interruptDone(cursor)) pumpHost();
        if (fault) return;
    }
    advanceSlaves(fence);
    cursor = fence;
}

void Controller::beginHost(std::uint32_t pc, std::uint32_t stack) {
    auto& host = *legacyHost;
    host.setReg(hostSp, stack);
    host.put(stack, sentinel, 4);
    host.jump(pc);
}

void Controller::returnHost(std::uint32_t value) {
    auto& host = *legacyHost;
    const auto stack = host.reg(hostSp);
    host.setReg(hostD0, value);
    host.jump(host.value(stack, 4));
    host.setReg(hostSp, stack + 4);
}

std::uint32_t Controller::argument(unsigned index) const {
    const auto& host = *legacyHost;
    return host.value(host.reg(hostSp) + 4 * (index + 1), 4);
}

unsigned Controller::slaveArgument() {
    const auto index = argument(0);
    if (index >= slaves.size()) fail("Live control selected an unavailable Z80", index);
    return index;
}

bool Controller::checkHostPc() {
    const auto& host = *legacyHost;
    if (host.pc() < 0x60000 || host.pc() >= 0xc0000 || host.pc() == 0x9837a) {
        fault.set("68008 PC", "Left the modeled live driver", host.pc());
        return false;
    }
    return true;
}

#include "random_hall_task.inc"

bool Controller::hostBoundary() {
    auto& host = *legacyHost;
    if (freezeServices()) return true;
    switch (host.pc()) {
    case 0x98608:
    case 0x98614:
        break;
    case 0x984b4:
        host.put(argument(1), 0, 4);
        break;
    case 0x9847e: {
        const auto address = argument(0), token = argument(1);
        const unsigned status = token == 0 ? 6 : host.value(address, 4) == 0 ? 0 : 5;
        if (status == 0) host.put(address, token, 4);
        host.put(argument(2), status, 4);
        returnHost(status);
        return true;
    }
    case 0x98498: {
        const auto address = argument(0), token = host.value(address, 4);
        if (token) host.put(address, 0, 4);
        host.put(argument(2), 0, 4);
        returnHost(token);
        return true;
    }
#ifdef LEX480_EXTENDED_REVERBS
    case 0x9856c: {
        // The finite Random Hall reload deletes any previous freeze task.
        // Its tasks 0x2c/0x2d do not exist on the streamed finite path.
        // ROM service 1 returns 1 for an absent task (0605ac → 0610c6).
        const auto caller = host.value(host.reg(hostSp), 4);
        const auto task = argument(0);
        if (caller != 0x72e4a || host.value(0xbe70, 2) != 0x67 || argument(1) != 0 ||
            (task != 0x2c && task != 0x2d) || host.value(0xbb3a + 2 * (task - 0x2c), 2) == 64)
            return false;
        host.put(argument(2), 1, 4);
        returnHost(1);
        return true;
    }
#endif
    case 0x98440:
        returnHost(ticks);
        return true;
    case 0x9845e:
        ticks += argument(0);
        break;
    case 0x89754: case 0x897a2: case 0x897f0: {
        const auto pc = host.pc();
        const unsigned size = pc == 0x89754 ? 1 : pc == 0x897a2 ? 2 : 4;
        const auto destination = argument(1), value = argument(2);
        const auto id = slaveArgument();
        if (fault) return true;
        auto& slave = slaves[id].cpu;
        const std::array<std::uint8_t, 4> bytes{
            static_cast<std::uint8_t>(value >> 24), static_cast<std::uint8_t>(value >> 16),
            static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value)};
        slave.putBytes(destination, std::span(bytes).last(size));
        break;
    }
    case 0x8983e: {
        const auto id = slaveArgument();
        if (fault) return true;
        slaves[id].cpu.copyTo(argument(1), host, argument(2), argument(3));
        break;
    }
    case 0x893c4:
        fault.set("68008 PC", "PCTL store needs a clocked HSP reset edge", host.pc(), host.reg(hostA0));
        return true;
    case 0x89154: case 0x893e0: case 0x89534: case 0x89930:
        fail("Live path reached a staged reset or untimed mailbox boundary", host.pc());
        return true;
    default:
        return false;
    }
    returnHost(0);
    return true;
}

#include "twin_delays_control.inc"
#include "large_hall_control.inc"
#include "effects_control.inc"
#include "mastering_control.inc"
#include "compressor_control.inc"
#include "frequency_dynamics_control.inc"
#include "prime_time_control.inc"
#include "pitch_control.inc"
#include "parametric_eq_control.inc"
#include "doppler_control.inc"
#include "ambience_control.inc"
#include "random_hall_control.inc"
#include "spatial_control.inc"
#include "random_hall_freeze.inc"

void Controller::appendZ80(unsigned processor, std::uint8_t opcode, std::span<const std::uint8_t> data,
                           std::uint8_t firstByte) {
    if (nativeCommandCount == nativeCommands.size() || data.size() > nativeCommands.front().data.size()) {
        fail("Native Z80 command buffer exceeded");
        return;
    }
    auto& command = nativeCommands[nativeCommandCount++];
    command.processor = processor;
    command.opcode = opcode;
    command.firstByte = firstByte;
    command.size = static_cast<std::uint8_t>(data.size());
    command.action = Z80Command::Action::Mailbox;
    std::copy(data.begin(), data.end(), command.data.begin());
}

void Controller::advanceNativeEdit() {
    if (usesHallControl() && current.parameter == 0 && nextNativeCommand > 0) {
        const auto& done = nativeCommands[nextNativeCommand - 1];
        if (done.opcode == 0x29) peakSubscribers |= 1u << done.processor;
    }
    if (nextNativeCommand < nativeCommandCount &&
        nativeCommands[nextNativeCommand].action == Z80Command::Action::StartFreeze) {
        armFreezeTask();
        ++nextNativeCommand;
    }
    if (nativeFamily == ControlFamily::Pitch && applyPitchCommands()) return;
    if (parametricEqCurves && applyEqCommands()) return;
    if (nextNativeCommand == nativeCommandCount) {
        nextNativeCommand = nativeCommandCount = 0;
        editing = false;
        emit(cursor, -1, ParameterDone, 0, current.parameter, current.value, 2);
        return;
    }

    const auto& message = nativeCommands[nextNativeCommand];
    if (message.action == Z80Command::Action::WaitForFreezeFilter &&
        slaves[message.processor].cpu.value(0x1f06, 1)) {
        nativeFreeze.editWake = irqNumber + 1;
        return;
    }
    nativeFreeze.editWake = 0;
    if (nativeFamily == ControlFamily::Pitch && !slaves[message.processor].interruptDone(cursor)) {
        waitingSlave = message.processor;
        return;
    }
    ++nextNativeCommand;
    if (message.action == Z80Command::Action::ResetHall) {
#ifdef LEX480_HALL_RESET_PROBE
        beginNativeHallReset();
#endif
        return;
    }
    if (usesHallControl() || nativeFamily == ControlFamily::Ambience || nativeFamily == ControlFamily::RandomHall)
        loadHallCommandData(message.processor, message.opcode);
#ifdef LEX480_SMOOTH_DELAY_ADDRESSES
    // A Spread, Decay Optimization or startup command may replace the same address.
    if (dabFeedback && (usesHallControl() || nativeFamily == ControlFamily::RandomHall || nativeFamily == ControlFamily::Ambience)
        && (message.opcode == 0x07 || message.opcode == 0x08 || message.opcode == 0x37 || message.opcode == 0x38)
        && message.firstByte == 1 && message.size >= 3) {
        const auto offsetWord = (message.data[0] + hallWcsRotation) % words;
        auto& write = delayAddressWrites[message.processor];
        write = {};
        lex480_hsp_expect_delay_address(hsp.get(), message.processor, offsetWord, 0, false);
        const bool retuneReverbTaps = message.opcode == 0x07
            && (current.parameter == hallPreDelay || current.parameter == hallSpread
                || (nativeFamily == ControlFamily::RandomHall && current.parameter == randomHallDecayOptimization)
                || (nativeFamily == ControlFamily::Ambience && (current.parameter == 9 || current.parameter == 10)));
        if (retuneReverbTaps || message.opcode == 0x38) write.offsetWord = offsetWord;
    }
#endif
    sendZ80(message.processor, message.opcode, std::span(message.data).first(message.size), message.firstByte);
    waitingSlave = message.processor;
}

void Controller::queueEdit(const Lex480Edit& edit) {
    if (queuedEdits == maxEdits) {
        fail("Live edit queue is full");
        return;
    }
    editQueue[(editHead + queuedEdits++) % maxEdits] = edit;
    automation = true;
    pumpHost();
}

void Controller::publishHostBus() {
    auto& host = *legacyHost;
    for (const auto& write : host.captured()) {
        if (write.address == 0xc0015) {
            // SP0WR/ latches the two active-low INT inputs together.
            const unsigned falling = pitchPctl & ~write.value;
            if (write.size != 1 || ((pitchPctl ^ write.value) & 0x0au)) {
                fault.set("68008 PC", "Pitch PCTL reaches an unsupported reset", write.pc, write.value);
                break;
            }
            for (unsigned id = 0; id < slaves.size(); ++id) {
                if (falling & (1u << (id * 2))) {
                    const unsigned event = 0xe454u + 4u * id;
                    host.put(event, 0, 4);
                    pitchSync[id] = true;
                    slaves[id].irqPending = true;
                }
            }
            pitchPctl = write.value;
        } else {
            const unsigned id = (write.address >> 14) & 1u;
            const unsigned offset = write.address - slaveBus[id];
            if (write.size > 4 || offset + write.size > 0x2000) {
                fault.set("68008 PC", "DMA crosses slave RAM boundary", write.pc, write.address);
                break;
            }
            const std::array<std::uint8_t, 4> bytes{
                static_cast<std::uint8_t>(write.value >> 24), static_cast<std::uint8_t>(write.value >> 16),
                static_cast<std::uint8_t>(write.value >> 8), static_cast<std::uint8_t>(write.value)};
            slaves[id].cpu.putBytes(offset, std::span(bytes).last(write.size));
            emit(cursor, id, HostRam, write.pc, offset, write.value, write.size);
        }
    }
    host.clearWrites();
}

bool Controller::pitchHostWait() {
    auto& host = *legacyHost;
    if (host.pc() == 0x89bde || host.pc() == 0x89be4) {
        // Both tests use the same word-clock line as the Z80 scheduler.
        const bool high = cursor % words < words / 2;
        const auto value = host.value(0x4400d, 1) & ~4u;
        host.put(0x4400d, value | (high ? 4u : 0u), 1);
        return high != (host.pc() == 0x89be4);
    }
    if (host.pc() != 0x98498) return false;
    const auto address = argument(0);
    for (unsigned id = 0; id < slaves.size(); ++id) {
        if (address != 0xe454u + 4u * id || !pitchSync[id]) continue;
        if (!slaves[id].interruptDone(cursor)) return true;
        if (!host.value(address, 4)) {
            fault.set("68008 PC", "Pitch slave returned without SLAVEINT", host.pc(), id);
            return true;
        }
        pitchSync[id] = false;
    }
    return false;
}

#ifdef LEX480_SMOOTH_PARAMETER_STEPS
bool Controller::smoothCoefficients(unsigned parameter) const noexcept {
    if (usesHallControl() || nativeFamily == ControlFamily::RandomHall) {
        if (parameter == hallSize) return false;
#ifdef LEX480_SMOOTH_DELAY_ADDRESSES
        const auto echoLimit = usesHallControl() ? hallFirstFilter : 15u;
        const bool echoTime = parameter >= hallFirstEcho && parameter < echoLimit && (parameter - hallFirstEcho) % 2 == 0;
        return parameter != hallPreDelay && parameter != hallSpread && !echoTime;
#else
        return true;
#endif
    }
    switch (nativeFamily) {
    case ControlFamily::Ambience:
        return parameter != AmbienceControls::size && parameter < 9;
    case ControlFamily::TwinDelays:
        // The Z80 silences the tap before moving its address.
        return parameter < delay1L || (parameter >= firstDelayFeedback && parameter != delayMaster);
    case ControlFamily::Effects:
        return true;
    case ControlFamily::PrimeTime:
        return parameter == 6 || parameter >= 15; // Mix, treble and pan.
    case ControlFamily::Pitch:
        return parameter >= 2 && parameter <= 4; // Feedback and mix.
    case ControlFamily::Panorama:
        return parameter < 5; // Input and gain controls.
    default:
        return masteringFamily != 0;
    }
}
#endif

void Controller::pumpHost() {
    if (fault) return;
    if (nativeFreeze.slave >= 0 || (!editing && nativeFreezeRunnable())) {
        if (nativeFreezeRunnable()) runNativeFreeze();
        if (fault || nativeFreeze.slave >= 0) return;
    }
    if (freeze.slave >= 0 || (!editing && freezeRunnable())) {
        if (freezeRunnable()) runFreeze();
        if (fault || freeze.slave >= 0) return;
    }
    if (pitchSyncEdge) {
        clockNativePitchSync();
        return;
    }
    if (waitingSlave >= 0 && !slaves[waitingSlave].interruptDone(cursor)) return;
    if (freeze.foregroundWake > irqNumber) return;
    if (nativeFreeze.editWake) {
        if (nativeFreeze.editWake <= irqNumber) advanceNativeEdit();
        return;
    }
    if (!queuedEdits && !editing) return;
    const auto start = profiling ? Clock::now() : Clock::time_point{};
    const auto cpuStart = profiling ? threadNanos() : 0;
    if (waitingSlave >= 0) {
        waitingSlave = -1;
        if (nativeCommandCount) {
            advanceNativeEdit();
            return;
        }
        returnHost(0);
    }
#ifdef LEX480_HALL_RESET_PROBE
    if (resetProbe.native && resetProbe.active) {
        while (resetProbe.active && stepResetProbe() == ProbeStep::Retired) {}
        if (!fault && !resetProbe.active) advanceNativeEdit();
        return;
    }
#endif
    if (parametricEqCurves && editing && nativeCommandCount) {
        advanceNativeEdit();
        return;
    }
    const bool startEdit = !editing;
    if (startEdit) {
        current = editQueue[editHead];
        editHead = (editHead + 1) % maxEdits;
        --queuedEdits;
        editing = true;
        if (current.parameter != lex480LarcActionEdit) {
            const auto offset = 16 + 2 * current.parameter;
            if (offset + 1 < record.size()) {
#ifdef LEX480_SMOOTH_PARAMETER_STEPS
                const auto prior = (unsigned{record[offset]} << 8) | record[offset + 1];
                if (prior != current.value && smoothCoefficients(current.parameter))
                    parameterSmoothing.beginCoefficients();
#endif
                record[offset] = static_cast<std::uint8_t>(current.value >> 8);
                record[offset + 1] = static_cast<std::uint8_t>(current.value);
            }
        }
        if (editTwinDelays() || editLargeHall() || editEffects() || editPrimeTime() || editAmbience() ||
            editRandomHall() || editSpatialControl() || editPitch() || editDoppler() || editMastering() ||
            editParametricEq() || editCompressor() || editFrequencyDynamics()) return;
    }
    if (!legacyHost) {
        fail("No control path for native program", current.parameter);
        return;
    }
    auto& host = *legacyHost;
    if (startEdit) {
        if (current.parameter == lex480LarcActionEdit) {
            // Pitch SNC and Doppler PLAY use action 0 of their active LARC layout.
            emit(cursor, -1, ParameterStart, 0x07be76, current.parameter, current.value, 2);
            beginHost(0x07be76, 0xb800);
            host.put(0xb804, 0, 4);
            host.put(0xb808, 0, 4);
            host.put(0xb80c, 1, 4);
        } else {
            const bool randomInfinite = host.value(0xbe70, 2) == 0x67 &&
                (freeze.live || host.value(0xbb3a, 2) == 64 || (current.parameter == 2 && current.value == 64));
            if (pitchBoard || dopplerBoard || masteringFamily || randomInfinite || useRomFader) {
                // One iteration of the original record-load transaction.
                // Whole-record redispatch replaces Glide with Fine, or
                // re-applies finite feedback coefficients during Infinite.
                host.put(0xbba2 + 2 * current.parameter, current.value, 2);
                emit(cursor, -1, ParameterStart, 0x07c7f4, current.parameter, current.value, 2);
                beginHost(0x07c7f4, 0xb800);
                host.put(0xb804, 0, 4);
                host.put(0xb808, current.parameter, 4);
                markSingleEdit = true;
            } else {
                host.putBytes(0x8000, record);
                emit(cursor, -1, ParameterStart, 0x07a778, current.parameter, current.value, 2);
                beginHost(0x07a778, 0xb800);
                host.put(0xb804, 0, 4);
                host.put(0xb808, 0x8000, 4);
            }
        }
    }
    constexpr unsigned instructionLimit = 500000;
    for (unsigned step = 0; step < instructionLimit && !fault; ++step) {
        if (host.pc() == sentinel) {
            if (markSingleEdit) {
                markSingleEdit = false;
                beginHost(0x07bd9e, 0xb800);
                host.put(0xb804, 0, 4);
                host.put(0xb808, current.parameter, 4);
                continue;
            }
            emit(cursor, -1, ParameterDone, sentinel, current.parameter, current.value, 2);
            editing = false;
            if (profiling) {
                profiling->hostCpuNanos += threadNanos() - cpuStart;
                profiling->hostNanos += nanosSince(start);
            }
            return;
        }
#ifdef LEX480_HALL_RESET_PROBE
        if (resetProbe.enabled) {
            if (resetProbe.timerPending && host.reg(resetProbe.ipl) < 5) return;
            if (resetProbe.active || host.pc() == 0x893c4) {
                const auto disposition = stepResetProbe();
                if (disposition == ProbeStep::Wait || fault) return;
                if (disposition == ProbeStep::Retired) continue;
            }
        }
#endif
        if (host.pc() == 0x9845e && host.value(0xbe70, 2) == 0x67 &&
            host.value(host.reg(hostSp), 4) == 0x72cb6 && argument(0) == 1) {
            // Foreground re-entry to Infinite can wait for the end of a
            // previous Z80 filter transition on the same ROM sleep service.
            host.setReg(hostD1, 1);
            freeze.foregroundWake = irqNumber + 1;
            returnHost(0);
            return;
        }
        if (pitchBoard && pitchHostWait()) return;
        if (masteringFamily && hostBusWatch == PcodeCpu::Watch::SlaveAperture &&
            (host.pc() == 0x6e4a2 || host.pc() == 0x6ed98)) {
            // TST.B $1f06(A2) waits until the Z80 has consumed its command.
            const auto base = host.reg(hostA2);
            const unsigned id = base == slaveBus[1] ? 1 : 0;
            if (base != slaveBus[id]) {
                fault.set("68008 PC", "EQ poll outside slave RAM", host.pc(), base);
                return;
            }
            const auto busy = slaves[id].cpu.value(0x1f06, 1);
            host.put(base + 0x1f06, busy, 1);
            if (busy) return;
        }
        if (host.pc() == 0x89930) {
            const auto id = slaveArgument();
            if (fault) return;
            waitingSlave = id;
            slaves[waitingSlave].irqPending = true;
            if (profiling) {
                profiling->hostCpuNanos += threadNanos() - cpuStart;
                profiling->hostNanos += nanosSince(start);
            }
            return;
        }
        if (host.inHostArithmetic()
#ifdef LEX480_HALL_RESET_PROBE
            && !resetProbe.timerPending
#endif
        ) {
            const auto retired = host.runHostArithmetic(instructionLimit - step);
            if (fault) return;
            step += retired - 1;
            continue;
        }
        if (hostBusWatch == PcodeCpu::Watch::PrimeAperture) supplyPrimeSlaveRead();
        if (!checkHostPc() || (!hostBoundary() && !host.step())) return;
        if (hostBusWatch != PcodeCpu::Watch::Off) publishHostBus();
    }
    fail("68008 exceeded the live parameter step bound", host.pc());
}

void Controller::capturePeaks(const std::uint32_t* input, unsigned boundary, bool before) {
    const auto& gates = adcGates[frames % adcGates.size()];
    if (gates.frame != frames) return;
    // At most one timer interrupt falls within a frame. The ADC holds one code for the frame.
    for (unsigned channel = 0; channel < 2; ++channel) {
        const bool gated = before ? gates.first[channel] < boundary :
            gates.first[channel] < words && gates.last[channel] >= boundary;
        const auto code = input[channel];
        if (gated && !(code & 0x20000)) peak[channel] = std::max(peak[channel], code >> 9);
    }
}

bool Controller::serviceRomPeak(std::uint64_t irq) {
    auto& host = *legacyHost;
    host.put(0xc0003, peak[0], 1);
    host.put(0xc0004, peak[1], 1);
    const auto pc = host.pc();
    const auto registerCount = host.registerNames().size();
    std::array<std::uint32_t, 32> registers;
    if (registerCount > registers.size()) {
        fail("Too many live host registers");
        return false;
    }
    for (unsigned i = 0; i < registerCount; ++i) registers[i] = host.reg(i);
    host.setWatch(PcodeCpu::Watch::Peak);
    beginHost(0x6732e, 0xb600);
    unsigned step = 0;
    while (host.pc() != 0x671be && step++ < 500000 && !fault) {
#ifdef LEX480_HALL_RESET_PROBE
        // ROM's 067390 BNE exits the peak handler without slave DMA while
        // the loader owns the aperture. The fixture restores its saved
        // register context at either original ISR exit.
        if (resetProbe.enabled && host.pc() == 0x67218 && host.value(0x421,1)) {
            emit(irq,-1,ProbePeakExit,host.pc(),0x421,1,0);
            break;
        }
#endif
        if (!checkHostPc() || (!hostBoundary() && !host.step())) return false;
    }
    if (fault) return false;
    if (host.pc() != 0x671be
#ifdef LEX480_HALL_RESET_PROBE
        && !(resetProbe.enabled && host.pc()==0x67218 && host.value(0x421,1))
#endif
    ) {
        fail("68008 exceeded the peak ISR step bound", host.pc());
        return false;
    }
    host.setWatch(hostBusWatch);
    host.jump(pc);
    for (unsigned i = 0; i < registerCount; ++i) host.setReg(i, registers[i]);
    for (const auto& write : host.captured()) {
        if (write.pc != 0x673a4 || write.size != 4) {
            fail("Unexpected write from the original host peak handler", write.pc);
            return false;
        }
        if (write.address == 0) {
            emit(irq, -1, HostRam, write.pc, 0, write.value, 4);
        } else {
            const unsigned id = write.address == slaveBus[0] + 0x1ef0 ? 0 : 1;
            auto& slave = slaves[id];
            const std::array<std::uint8_t, 4> bytes{
                static_cast<std::uint8_t>(write.value >> 24), static_cast<std::uint8_t>(write.value >> 16),
                static_cast<std::uint8_t>(write.value >> 8), static_cast<std::uint8_t>(write.value)};
            slave.cpu.putBytes(0x1ef0, bytes);
            emit(slave.tick, id, PeakDma, write.pc, 0x1ef0, write.value, 4);
        }
    }
    host.clearWrites();
    return true;
}

unsigned Controller::timer(std::uint64_t deadline, const std::uint32_t* input) {
    unsigned boundary = 0;
    while (!fault) {
        auto irq = nextTimerTick();
#ifdef LEX480_HALL_RESET_PROBE
        if (resetProbe.enabled) irq = std::max(irq,cursor);
#endif
        if (irq >= deadline) break;
        advance(irq);
#ifdef LEX480_HALL_RESET_PROBE
        const auto resetPc = resetProbe.native && resetProbe.active ? resetProbe.writes[resetProbe.next].pc : 0;
        const auto timerPc = legacyHost ? legacyHost->pc() : resetPc;
        const bool masked = resetProbe.enabled && (legacyHost ? legacyHost->reg(resetProbe.ipl) >= 5 : resetProbe.masked);
        if (masked) {
            if (!resetProbe.timerPending) emit(irq,-1,ProbeIrqPending,timerPc,0x40005,5,0);
            resetProbe.timerPending = true;
            break;
        }
        if (resetProbe.timerPending) {
            emit(irq,-1,ProbeIrqService,timerPc,0x40005,5,0);
            resetProbe.timerPending = false;
        }
#endif
        for (unsigned id = 0; id < slaves.size(); ++id) advanceWcs(id, irq);
        if (fault) return boundary;
        boundary = static_cast<unsigned>(irq - frames * words);
        capturePeaks(input, boundary, true);
        const auto start = profiling ? Clock::now() : Clock::time_point{};
        const auto cpuStart = profiling ? threadNanos() : 0;
        emit(irq, -1, DuartIrq, 0x67324, 0x40005, 0x08);
        if (legacyHost) {
            if (!serviceRomPeak(irq)) return boundary;
#ifdef LEX480_HALL_RESET_PROBE
        } else if (resetProbe.loaderGuard) {
            emit(irq, -1, ProbePeakExit, 0x67218, 0x421, 1, 0);
#endif
        } else if (usesHallControl() || usesFrequencyDynamicsControl()) {
            serviceSlavePeaks();
        } else {
            // These programs sample input peaks on IRQ5 and have no DSP peak subscriptions.
            const auto peakWord = (std::uint32_t{peak[0]} << 24) | (std::uint32_t{peak[1]} << 16);
            emit(irq, -1, InputPeak, 0, 0, peakWord, 4);
        }
        peak.fill(0);
        ++irqNumber;
        ++ticks;
        if (profiling) {
            profiling->hostCpuNanos += threadNanos() - cpuStart;
            profiling->hostNanos += nanosSince(start);
        }
    }
    return boundary;
}

bool Controller::prepareHsp(std::uint64_t frame) {
    HspDecodeError detail;
    if (!lex480_hsp_prepare(hsp.get(), previous[0].data(), previous[1].data(), last[0].data(), last[1].data(),
                            raw[0].data(), raw[1].data(), &detail)) {
        hspDecodeFault(frame, detail);
        return false;
    }
    context = {previous, last, raw};
    haveContext = lex480_hsp_plan_repeats(hsp.get());
    return true;
}

void Controller::hspDecodeFault(std::uint64_t frame, const HspDecodeError& detail) {
    const auto packed = (detail.reason << 28) | (detail.slave << 27) |
        (detail.slot << 20) | (detail.phase << 18) | (detail.address << 9) | detail.undefinedMask;
    fault.set("HSP frame", "WCS plan could not be decoded", static_cast<unsigned>(frame), packed);
}

void Controller::hspRenderFault(std::uint64_t frame, const HspRenderError& detail) {
    fault.set("HSP frame", "WCS slot failed during execution", static_cast<unsigned>(frame),
              (detail.reason << 28) | (detail.slave << 27) | (detail.slot << 20));
}

unsigned Controller::audio(std::uint64_t start, const std::uint32_t* input, std::int32_t* output, unsigned count) {
    unsigned written = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto frame = start + i;
        pending[frame % pending.size()].apply(frame, raw);
        if (produced) {
            if ((!haveContext || context[0] != previous || context[1] != last || context[2] != raw) &&
                !prepareHsp(frame - 1)) return written;
#ifdef LEX480_SMOOTH_PARAMETER_STEPS
            lex480_hsp_control_frame(hsp.get(), frame - 1, parameterSmoothing.wasTracking(frame - 1));
#endif
            HspRenderError detail;
            if (!lex480_hsp_render(hsp.get(), lastInput.data(), output + 2 * written, 1, &detail)) {
                hspRenderFault(frame - 1, detail);
                return written;
            }
#ifdef LEX480_SMOOTH_PARAMETER_STEPS
            parameterSmoothing.applyResetEnvelope(frame - 1, output + 2 * written);
#endif
            ++written;
            previous = last;
        }
        last = raw;
        lastInput = {input[2 * i], input[2 * i + 1]};
        produced = true;
    }
    return written;
}

// cursor already reached first. No CPU can execute again until its next
// instruction, and a waiting host cannot run before the mailbox returns.
// In that interval WCS fetches on an unchanged page have no bus side effects.
std::uint64_t Controller::feedbackFence(std::uint64_t first, std::uint64_t limit) const noexcept {
    if (pendingHost()) {
        const auto waitingId = activeMailbox();
        if (waitingId < 0) return first;
        const auto& slave = slaves[waitingId];
        if (!slave.irqPending && slave.irqReturn < 0) {
            if (slave.irqComplete <= first) return first;
            limit = std::min(limit, slave.irqComplete - 1);
        }
    }
    for (unsigned id = 0; id < slaves.size(); ++id) {
        const auto& slave = slaves[id];
        if (slave.requestedPage != slave.active) return first;
        // A stalled read cannot retire before its final T-state. Revisit
        // the instruction then, or at an earlier host/timer/CPU boundary.
        limit = std::min(limit, std::max(slave.tick, slave.dabReadDue));
#ifdef LEX480_HALL_RESET_PROBE
        const auto clear = resetProbe.pins[id].pcclr;
        if (clear) limit = std::min(limit, clear - 1);
#endif
    }
    return std::max(first, limit);
}

template<bool Trace>
unsigned Controller::feedbackFrame(const std::uint32_t* input, std::int32_t* output) {
    const auto start = frames * words;
    unsigned irqBoundary = 0;
    auto nextTimer = nextTimerTick();
    std::uint64_t fence = start;
    auto& gates = adcGates[frames % adcGates.size()];
    std::array<const std::uint64_t*, 2> streams{};
#ifdef LEX480_HALL_PAGE_SEAM
    static constexpr auto constantPages = [] {
        std::array<std::array<unsigned char, words>, 2> pages{};
        pages[1].fill(1);
        return pages;
    }();
    std::array<const unsigned char*, 2> pages{};
#endif
    const auto* xfer = legacyHost ? legacyHost->ram().data() + 0xc0010 : nullptr;
    std::uint32_t xregIn = nativeXreg >> 6;
    for (unsigned index = 0; index < words; ++index) {
        const auto tick = start + index;
        if (tick == fence) {
            cursor = tick;
            if (tick >= nextTimer) {
                irqBoundary = std::max(irqBoundary,timer(tick+1,input));
                nextTimer = nextTimerTick();
            }
            if (fault) return 0;
            advance(tick + 1);
            if (fault) return 0;
            fence = feedbackFence(tick + 1, std::min(start + words, nextTimer));
            for (unsigned id = 0; id < slaves.size(); ++id) {
                auto& slave = slaves[id];
                // Until the fence neither CPU can rewrite this page. Future
                // fetches already taken by a write keep their saved bus words.
                if (slave.fetchTick == tick && slave.active == slave.requestedPage) {
                    streams[id] = slave.wcs[slave.active].data();
                    slave.fetchTick = fence;
                    slave.opHigh = (streams[id][fence - start - 1] & (std::uint64_t{0x20} << 40)) != 0;
#ifdef LEX480_HALL_PAGE_SEAM
                    pages[id] = constantPages[slave.active].data();
#endif
                } else {
                    advanceWcs(id, fence);
                    streams[id] = slave.streamWords.data();
#ifdef LEX480_HALL_PAGE_SEAM
                    pages[id] = slave.streamPages.data();
#endif
                }
            }
            if (fault) return 0;
            // Host RAM changes only at the scheduling boundary above.
            if (xfer)
                xregIn = (std::uint32_t{xfer[0]} | (std::uint32_t{xfer[1]} << 8) | (std::uint32_t{xfer[2]} << 16)) >> 6;
        }

        const std::array fetched{streams[0][index], streams[1][index]};
        // The peak ISR sees the slots consumed before its boundary. The last
        // ADC observation of the frame follows after all its slots run.
        for (auto word : fetched)
            if (const auto channel = adcChannel(word); channel >= 0)
                gates.capture(frames, index, static_cast<unsigned>(channel));
#ifdef LEX480_HALL_PAGE_SEAM
        // The decoder consumes the preceding fetch on this tick.
        lex480_hsp_probe_page_edges(hsp.get(),resetProbe.currentPageEdges);
        resetProbe.currentPageEdges = 0;
        for (unsigned id = 0; id < slaves.size(); ++id) {
            auto& slave = slaves[id];
            const auto page = pages[id][index];
            if (tick && page != slave.priorFetchedPage) resetProbe.currentPageEdges |= 1u << id;
            slave.priorFetchedPage = page;
        }
#endif
#ifdef LEX480_HALL_RESET_PROBE
        if (Trace && resetProbe.observeFetches) {
            for (unsigned id = 0; id < fetched.size(); ++id) {
                auto& previousWord = resetProbe.observedWords[id][index];
                if (!frames || fetched[id] != previousWord) {
                    emit(tick, id, ProbeFetch, 0, index, static_cast<unsigned>(fetched[id]), fetched[id] >> 32);
                    previousWord = fetched[id];
                }
            }
        }
#endif
        const unsigned slot = index == 0 ? words - 1 : index - 1;
        HspDecodeError decode;
        HspRenderError render{};
        std::array<std::int32_t, 2> captured;
        if constexpr (Trace) captured.fill(-1);
        const auto began = profiling ? Clock::now() : Clock::time_point{};
        const bool ok = lex480_hsp_feedback_word(hsp.get(), fetched.data(), slot,
            index == 0 ? lastInput.data() : input, xregIn, output, Trace ? captured.data() : nullptr, &decode, &render);
        if (profiling) profiling->hspNanos += nanosSince(began);
        if constexpr (Trace) {
            for (unsigned slave = 0; slave < captured.size(); ++slave) {
                if (captured[slave] >= 0) emit(tick, slave, DabCapture, 0, slot, captured[slave], 3);
                else if (captured[slave] == -2) emit(tick, slave, DabCapture, 0, slot, 0, 0);
            }
        }
        if (!ok) {
            cursor = tick + 1;
            const auto frame = frames - (index == 0 && frames != 0);
            if (decode.reason) hspDecodeFault(frame, decode);
            else hspRenderFault(frame, render);
            return 0;
        }
    }
    cursor = start + words;
    capturePeaks(input, irqBoundary, false);
    lastInput = {input[0], input[1]};
    return frames != 0;
}

int Controller::render(const std::uint32_t* input, std::int32_t* output, unsigned count,
                       const Lex480Edit* edits, unsigned editCount, Lex480Metrics* metrics) noexcept {
    if (fault) return -1;
    if (!input || !output || count == 0 || count > maxFrames || editCount > maxEdits || (editCount && !edits)) {
        fail("Invalid native block size or edit count");
        return -1;
    }
    for (unsigned i = 0; i < editCount; ++i) {
        const auto& edit = edits[i];
        const bool validWord = edit.parameter == lex480LarcActionEdit
            ? (pitchBoard || dopplerBoard || nativeFamily == ControlFamily::Pitch ||
               nativeFamily == ControlFamily::Doppler) && edit.value == 1
            : edit.value <= 0xffff && edit.parameter < faderWords;
        if (edit.offset >= count || (i > 0 && edit.offset < edits[i - 1].offset) || !validWord) {
            fail("Invalid native automation offset, order, index or value");
            return -1;
        }
    }
    for (unsigned i = 0; i < 2 * count; ++i) {
        if (input[i] > 0x3ffff) {
            fail("Native input code exceeds 18 bits", i);
            return -1;
        }
    }
    eventCount = 0;
    profiling = metrics;
    if (metrics) *metrics = {};
    automation = editing || queuedEdits;
    const auto hostInstructions = legacyHost ? legacyHost->instructions : 0;
    const auto specializedInstructions = legacyHost ? legacyHost->specializedInstructions : 0;
    const auto z80Instructions = slaves[0].cpu.instructions + slaves[1].cpu.instructions;
    const auto z80Specialized = slaves[0].cpu.specializedInstructions + slaves[1].cpu.specializedInstructions;
    blockStart = frames;
    unsigned nextEdit = 0;
    unsigned written = 0;
    for (unsigned i = 0; i < count; ++i) {
        while (nextEdit < editCount && edits[nextEdit].offset == i) queueEdit(edits[nextEdit++]);
        if (fault) return -1;
        const auto* frameInput = input + 2 * i;
        if (dabFeedback) {
#ifdef LEX480_SMOOTH_PARAMETER_STEPS
            lex480_hsp_control_frame(hsp.get(), frames, parameterSmoothing.observeCoefficients(frames));
#endif
            const auto rendered = traceEvents ? feedbackFrame<true>(frameInput, output + 2 * written)
                                              : feedbackFrame<false>(frameInput, output + 2 * written);
#ifdef LEX480_SMOOTH_PARAMETER_STEPS
            if (rendered) parameterSmoothing.applyResetEnvelope(frames - 1, output + 2 * written);
#endif
            written += rendered;
        } else {
            const auto end = (frames + 1) * words;
            const auto irqBoundary = timer(end, frameInput);
            if (!fault) advance(end);
            for (unsigned id = 0; id < slaves.size(); ++id) advanceWcs(id, end);
            capturePeaks(frameInput, irqBoundary, false);
#ifdef LEX480_SMOOTH_PARAMETER_STEPS
            parameterSmoothing.capture(frames);
#endif
        }
        if (fault) return -1;
        ++frames;
    }
    if (!dabFeedback) {
        const auto began = metrics ? Clock::now() : Clock::time_point{};
        written = audio(blockStart, input, output, count);
        if (metrics) metrics->hspNanos = nanosSince(began);
        if (fault) return -1;
    }
    if (metrics) {
        if (legacyHost) {
            metrics->hostInstructions = legacyHost->instructions - hostInstructions;
            metrics->hostSpecializedInstructions = legacyHost->specializedInstructions - specializedInstructions;
        }
        metrics->z80Instructions = slaves[0].cpu.instructions + slaves[1].cpu.instructions - z80Instructions;
        metrics->z80SpecializedInstructions = slaves[0].cpu.specializedInstructions +
            slaves[1].cpu.specializedInstructions - z80Specialized;
        metrics->automation = automation;
    }
    return static_cast<int>(written);
}

const char* Controller::errorText() const {
    if (fault)
        std::snprintf(error.data(), error.size(), "%s %06x: %s (%08x)",
                      fault.source, fault.location, fault.reason, fault.detail);
    return error.data();
}

#ifdef LEX480_HALL_RESET_PROBE
#include "hall_reset_probe_impl.inc"
#endif

void Controller::snapshot(int id, Lex480CpuState* state) const {
    *state = {};
    if (id < -1 || id >= static_cast<int>(slaves.size())) return;
    if (id < 0) {
        state->tick = cursor;
        state->irqCount = irqNumber;
        if (!legacyHost) return;
    } else {
        const auto& slave = slaves[id];
        state->tick = slave.tick;
        state->irqReturn = slave.irqReturn;
        state->irqPending = slave.irqPending;
    }
    const auto& cpu = id < 0 ? *legacyHost : slaves[id].cpu;
    state->pc = cpu.pc();
    state->instructions = cpu.instructions;
    state->interruptibleAt = cpu.interruptibleAt;
    state->registerCount = static_cast<std::uint32_t>(cpu.registerNames().size());
    for (unsigned i = 0; i < state->registerCount && i < std::size(state->registers); ++i)
        state->registers[i] = cpu.reg(i);
    state->ram = cpu.ram().data();
    state->ramSize = static_cast<std::uint32_t>(cpu.ram().size());
}

} // namespace
} // namespace lex480

struct Lex480Controller : lex480::Controller { using Controller::Controller; };

extern "C" {

void lex480_controller_clear_audio(Lex480Controller* board) noexcept { board->clearAudio(); }
bool lex480_controller_prepare_audio(Lex480Controller* board) noexcept { return board->prepareAudio(); }
void lex480_controller_set_event_trace(Lex480Controller* board, bool enabled) noexcept { board->setEventTrace(enabled); }
unsigned lex480_controller_edit_space(const Lex480Controller* board) noexcept { return board->editSpace(); }
std::uint32_t lex480_controller_pitch_readout(const Lex480Controller* board) noexcept { return board->pitchReadout(); }

Lex480Controller* lex480_controller_create(const char* prepared, const std::uint16_t* rows,
                                           const std::uint16_t* candidates, char* error, std::size_t capacity) {
    return lex480_controller_create_with_rom(prepared, rows, candidates, nullptr, error, capacity);
}

Lex480Controller* lex480_controller_create_with_rom(const char* prepared, const std::uint16_t* rows,
                                                    const std::uint16_t* candidates, const lex480::rom::Images* imported,
                                                    char* error, std::size_t capacity) {
    try {
        return new Lex480Controller(prepared, rows, candidates, imported);
    } catch (const std::exception& failure) {
        std::snprintf(error, capacity, "%s", failure.what());
        return nullptr;
    }
}

Lex480Controller* lex480_controller_create_factory_control(const char* prepared, const std::uint16_t* rows,
                                                            const std::uint16_t* candidates, const lex480::rom::Images* imported,
                                                            unsigned programNumber, Lex480FactoryControlMode mode,
                                                            char* error, std::size_t capacity) {
    try {
        if (!programNumber) throw std::runtime_error("Invalid V4.10 factory program number");
        return new Lex480Controller(prepared, rows, candidates, imported, programNumber, mode);
    } catch (const std::exception& failure) {
        std::snprintf(error, capacity, "%s", failure.what());
        return nullptr;
    }
}

Lex480Controller* lex480_controller_create_twin_delays(const char* prepared, const std::uint16_t* rows,
                                                       const std::uint16_t* candidates, const lex480::rom::Images* imported,
                                                       unsigned programNumber, Lex480TwinDelaysMode mode,
                                                       char* error, std::size_t capacity) {
    if (!lex480::rom::isTwinDelaysProgram(programNumber)) {
        std::snprintf(error, capacity, "%s", "Invalid Twin Delays factory number");
        return nullptr;
    }
    return lex480_controller_create_factory_control(prepared, rows, candidates, imported, programNumber,
                                                     mode, error, capacity);
}

Lex480Controller* lex480_controller_create_double_delay(const char* prepared, const std::uint16_t* rows,
                                                        const std::uint16_t* candidates, const lex480::rom::Images* imported,
                                                        Lex480DoubleDelayMode mode, char* error, std::size_t capacity) {
    return lex480_controller_create_twin_delays(prepared, rows, candidates, imported, 52, mode, error, capacity);
}

Lex480Controller* lex480_controller_create_large_hall(const char* prepared, const std::uint16_t* rows,
                                                      const std::uint16_t* candidates, const lex480::rom::Images* imported,
                                                      Lex480LargeHallMode mode, char* error, std::size_t capacity) {
    return lex480_controller_create_factory_control(prepared, rows, candidates, imported,
                                                     lex480::rom::largeHallProgram, mode, error, capacity);
}

void lex480_controller_destroy(Lex480Controller* board) { delete board; }

int lex480_controller_render(Lex480Controller* board, const std::uint32_t* input, std::int32_t* output,
                              unsigned frames, const Lex480Edit* edits, unsigned editCount,
                              Lex480Metrics* metrics) noexcept {
    return board->render(input, output, frames, edits, editCount, metrics);
}

const char* lex480_controller_error(const Lex480Controller* board) { return board->errorText(); }

const Lex480Event* lex480_controller_events(const Lex480Controller* board, unsigned* count) {
    *count = board->eventCount;
    return board->events.data();
}

void lex480_controller_state(const Lex480Controller* board, int cpu, Lex480CpuState* state) {
    board->snapshot(cpu, state);
}

void lex480_controller_prom_usage(const Lex480Controller* board, std::uint16_t* rows, std::uint8_t* used) {
    board->promUsage(rows, used);
}

std::uint64_t lex480_controller_wcs_writes(const Lex480Controller* board, unsigned slave) {
    return slave < board->wcsWrites.size() ? board->wcsWrites[slave] : 0;
}

void lex480_controller_count_host(Lex480Controller* board, std::uint32_t* counts, unsigned length) {
    board->countHost({counts, length});
}

void lex480_controller_count_z80(Lex480Controller* board, unsigned slave, std::uint32_t* counts, unsigned length) {
    board->countSlave(slave, {counts, length});
}

}
