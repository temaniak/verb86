// Included in the private Controller class only for the two-grant test.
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
} resetProbe;
void loadResetProbe(const std::filesystem::path&);
void finishProbeInstruction(unsigned, std::uint64_t, unsigned, unsigned, unsigned);
ProbeStep stepResetProbe();
