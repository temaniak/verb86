#pragma once

#include <algorithm>

namespace lex480 {

// Q is the LARC word, with 0 selecting Shelf. The top frequency of a
// wide bell has a smaller cut range. The high shelf can use the full range.
constexpr unsigned eqMinimumGain(unsigned frequency, unsigned quality, bool highBand) noexcept {
    if (highBand && quality == 0) return 0;
    const auto q = quality == 0 ? 0u : quality - 1;
    if (q < 2 && frequency >= 32) return frequency < 46 ? frequency - 30 : 14;
    if (q == 2 && frequency >= 40) return frequency == 51 ? 12 : std::min(frequency - 38, 10u);
    if (q == 3 && frequency >= 45) return frequency == 51 ? 8 : std::min(frequency - 43, 6u);
    if (q == 4 && frequency >= 49) return 2 * (frequency - 48);
    return q == 5 && frequency == 51 ? 4 : 0;
}

} // namespace lex480
