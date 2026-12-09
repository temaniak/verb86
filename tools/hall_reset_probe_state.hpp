// Clocked HSP reset. The reference schedule also supports the two BUSACK phases.
enum class ProbeStep { Ordinary, Wait, Retired };
struct ProbeWrite {
    std::uint64_t clocks;
    unsigned pc, address, value, width;
};
struct ResetProbe {
    struct Pins {
        bool reset = false, ack = false, requesting = false, firstWindow = false;
        std::uint64_t start = 0, as96 = 0, ack96 = 0, pcclr = 0, lastPeripheral = 0;
    };
    std::array<Pins, 2> pins{};
    std::array<std::array<std::uint64_t, words>, 2> observedWords{};
    std::vector<ProbeWrite> writes;
    std::size_t next = 0;
    std::uint64_t lastSlaveInt = 0, epoch96 = 0, lastBeat96 = 0, highBeat96 = 0;
    unsigned grant = 0, ipl = 0;
    unsigned hostA2 = 0, hostA3 = 0;
    unsigned currentPageEdges = 0;
    bool enabled = false, active = false, block = false, timerPending = false, observeFetches = false;
    bool native = false, masked = false, loaderGuard = false;
    unsigned pctl = 0x0f;
} resetProbe;
void loadResetProbe(const std::filesystem::path&);
void prepareNativeHallReset(std::span<const std::uint8_t> overlay);
void beginNativeHallReset();
void finishProbeInstruction(unsigned, std::uint64_t, unsigned, unsigned, unsigned);
ProbeStep stepResetProbe();
