#pragma once

#include <cstdint>

namespace factory {

// Keep the old Program coordinate for host automation and saved sessions.
constexpr bool publishedFactoryNumber(std::int32_t number) noexcept {
#if defined(LEX480_VERB86) || defined(LEX480_PORTABLE_FACTORY)
    return number != 82; // 9.2 Stereo Adjust
#else
    (void)number;
    return true;
#endif
}

} // namespace factory
