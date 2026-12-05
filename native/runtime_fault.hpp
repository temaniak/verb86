#pragma once

#include <cstdint>

namespace lex480 {

// Format errors outside the audio thread. A stopped stream keeps the first fault.
struct RuntimeFault {
    const char* source = nullptr;
    const char* reason = nullptr;
    std::uint32_t location = 0;
    std::uint32_t detail = 0;

    explicit operator bool() const noexcept { return reason != nullptr; }

    void set(const char* from, const char* why, std::uint32_t where, std::uint32_t data = 0) noexcept {
        if (reason) return;
        source = from;
        reason = why;
        location = where;
        detail = data;
    }
};

} // namespace lex480
