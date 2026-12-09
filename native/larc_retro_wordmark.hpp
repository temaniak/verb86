#pragma once

#include "larc_retro_style.hpp"
#include <string_view>

namespace retro {

inline void paintWordmark(juce::Graphics& g, int left, int top, const Palette& palette, bool mono) {
    static constexpr std::string_view glyphs[6][12]{
    {"###...###", "###...###", "###...###", ".###.###.", ".###.###.", "..#####..", "..#####..", "...###...", "...###..."},
    {".#######.", "#########", "###...###", "###...###", "#########", "###......", "###......", "#########", ".#######."},
    {"###.####.", "#########", "#########", "####.....", "###......", "###......", "###......", "###......", "###......"},
    {"###......", "###......", "###......", "########.", "#########", "###...###", "###...###", "###...###", "###...###", "###...###", "#########", "########."},
    {".#######.", "#########", "###...###", "###...###", "###...###", ".#######.", "#########", "###...###", "###...###", "###...###", "#########", ".#######."},
    {".########", "#########", "###......", "###......", "###......", "########.", "#########", "###...###", "###...###", "###...###", "#########", ".#######."},
    };
    for (const int offset : {2, 0}) {
        for (int glyph = 0; glyph < 6; ++glyph) {
            g.setColour(offset ? palette.lavender : glyph < 4 ? palette.paper : mono ? palette.cyan : palette.amber);
            const auto lines = glyphs[glyph][9].empty() ? 9 : 12;
            for (int y = 0; y < lines; ++y)
                for (int x = 0; x < 9; ++x)
                    if (glyphs[glyph][y][x] == '#')
                        g.fillRect(left + 20 * glyph + 2 * x + offset, top + 2 * (12 - lines + y) + offset, 2, 2);
        }
    }
    g.setColour(palette.paper);
    text(g, "CLASSIC DIGITAL", {left, top + 32, 120, lineHeight}, Justification::centred);
    text(g, "REVERB EMULATION", {left, top + 44, 120, lineHeight}, Justification::centred);
}

} // namespace retro
