#pragma once
#include <cstdint>
#ifdef _MSC_VER
#include <cstdlib>
#endif
namespace lex480 {
#ifdef _MSC_VER
inline std::uint16_t byteSwap(std::uint16_t x) noexcept { return _byteswap_ushort(x); }
inline std::uint32_t byteSwap(std::uint32_t x) noexcept { return _byteswap_ulong(x); }
inline std::uint64_t byteSwap(std::uint64_t x) noexcept { return _byteswap_uint64(x); }
#else
inline std::uint16_t byteSwap(std::uint16_t x) noexcept { return __builtin_bswap16(x); }
inline std::uint32_t byteSwap(std::uint32_t x) noexcept { return __builtin_bswap32(x); }
inline std::uint64_t byteSwap(std::uint64_t x) noexcept { return __builtin_bswap64(x); }
#endif
}
