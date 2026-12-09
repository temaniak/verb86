#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace lex480::rom {

enum class Status : std::uint32_t { Missing, Loading, Ready, Invalid, CacheError, SaveError };

constexpr bool usesMasteringProms(unsigned algorithm) noexcept {
    return algorithm == 0x0f || algorithm == 0x32 || algorithm == 0x70 || algorithm == 0x82;
}

inline constexpr unsigned largeHallProgram = 1;
inline constexpr unsigned firstTwinDelaysProgram = 51;
inline constexpr unsigned lastTwinDelaysProgram = 60;
constexpr bool isTwinDelaysProgram(unsigned number) noexcept {
    return number >= firstTwinDelaysProgram && number <= lastTwinDelaysProgram;
}

struct Chip {
    std::uint32_t address;
    std::size_t size;
    std::string_view sha256;
};

inline constexpr std::uint32_t base = 0x20000;
inline constexpr auto z80Size = 0xb00u;
inline constexpr std::array chips{
    Chip{0x20000, 0x10000, "a3f8a49c987950de3dd3fbbc953c4cc015f0a8823c09ecbedc7db32a942339f1"},
    Chip{0x60000, 0x20000, "12d4361967a1bfd04d70e46cd67a25002d1796f8ab1c72519b279eb60e61cbd1"},
    Chip{0x80000, 0x20000, "a04a308fdc18e430f19fff001224a92aabc1bc71b0debff10f77d6e381918195"},
    Chip{0xa0000, 0x20000, "1a40619170b915577c0e33d0e1554ad7d4b37e65611b58eed40309360a9d845f"},
};
// The loader runs in Z80 SRAM. Keep its saved state bytes and the IM1
// jump operand, which programs such as Prime Time replace during startup.
inline constexpr std::array<std::pair<std::uint32_t, std::size_t>, 4> z80Code{{
    {0, 0x27}, {0x29, 1}, {0x2c, 0x39 - 0x2c}, {0x3b, z80Size - 0x3b}
}};

struct Images {
    std::array<std::uint8_t, 0xa0000> host;
    std::array<std::uint8_t, z80Size> z80;
};

// Only the selected path is persisted. The archive is read in place.
std::string selectedPath();
bool rememberPath(std::string_view path);
std::unique_ptr<Images> read(std::string_view path);

} // namespace lex480::rom
