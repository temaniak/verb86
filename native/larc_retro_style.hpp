#pragma once

#include "departure_mono_data.hpp"
#include <juce_gui_basics/juce_gui_basics.h>
#include <algorithm>
#include <array>
#include <cmath>

namespace retro {

using juce::Colour;

struct Palette {
    juce::Colour ink, panel, rail, screen, slate, rule, steel, paper, cyan, mint, teal, amber, lavender, baseline;
    std::array<juce::Colour, 4> taps;
};

inline const Palette colourPalette{
    Colour{0xff0b153d}, Colour{0xff192650}, Colour{0xff28386c}, Colour{0xff15577e}, Colour{0xff385789}, Colour{0xffa9bcd5},
    Colour{0xff889dbe}, Colour{0xfff1e8d0}, Colour{0xffa4dbe4}, Colour{0xff6ae6d3}, Colour{0xff117575}, Colour{0xffffc565},
    Colour{0xffbf9de7}, Colour{0xff2aa99f}, {{Colour{0xff6ae6d3}, Colour{0xff86b7fd}, Colour{0xffbf9de7}, Colour{0xffe48669}}}
};
inline const Palette monoPalette{
    Colour{0xff000000}, Colour{0xff181818}, Colour{0xff2b2b2b}, Colour{0xff363636}, Colour{0xff484848}, Colour{0xffa6a6a6},
    Colour{0xff777777}, Colour{0xffededed}, Colour{0xffcccccc}, Colour{0xffffffff}, Colour{0xff363636}, Colour{0xffededed},
    Colour{0xffa6a6a6}, Colour{0xff777777}, {{Colour{0xffffffff}, Colour{0xffcccccc}, Colour{0xffa6a6a6}, Colour{0xff858585}}}
};
inline constexpr int cellHeight = 26, gap = 3, lineHeight = 12;
using juce::Justification;

inline juce::Font font() {
    static const auto face = [] {
        juce::MemoryOutputStream bytes;
        if (!juce::Base64::convertFromBase64(bytes, departureMono)) return juce::Typeface::Ptr{};
        return juce::Typeface::createSystemTypefaceFor(bytes.getData(), bytes.getDataSize());
    }();
    return face ? juce::Font(juce::FontOptions(face).withPointHeight(11.0f))
                : juce::Font(juce::FontOptions(juce::Font::getDefaultMonospacedFontName(), 11.0f, juce::Font::plain));
}

inline void box(juce::Graphics& g, juce::Rectangle<int> r, juce::Colour fill, juce::Colour edge) {
    g.setColour(fill);
    g.fillRect(r);
    g.setColour(edge);
    g.drawRect(r);
}

inline void text(juce::Graphics& g, const juce::String& value, juce::Rectangle<int> r,
                 Justification align, bool wrap = false) {
    g.setFont(font());
    auto split = value.indexOfChar('\n');
    auto nextLine = split + 1;
    if (split < 0 && wrap && value.length() * 7 > r.getWidth()) {
        for (int i = 0; i < value.length(); ++i) {
            const auto c = value[i];
            if (c != ' ' && c != '-') continue;
            const int end = i + (c == '-');
            if (end * 7 > r.getWidth()) break;
            split = end;
            nextLine = i + 1;
        }
    }
    if (split < 0) {
        g.drawText(value, r, align, true);
        return;
    }
    auto top = r.removeFromTop(r.getHeight() / 2);
    g.drawText(value.substring(0, split), top, align, true);
    g.drawText(value.substring(nextLine), r, align, true);
}

enum class Face { Key, Step, Program, Bank, Route, Parameter, Choice, Row, Menu, Heading, Option };

class Button final : public juce::Button {
public:
    Button() : juce::Button("") {}

    void setFace(Face next) { face = next; }
    void setPalette(const Palette& next) { palette = &next; }
    void setTrailingText(const juce::String& value) { trailing = value; }
    void setTint(juce::Colour colour) {
        if (colour != tint) { tint = colour; repaint(); }
    }
    void setOpen(bool open) {
        if (open != expanded) { expanded = open; repaint(); }
    }

private:
    void paintButton(juce::Graphics& g, bool hover, bool down) override {
        const auto& p = *palette;
        const bool parameter = face == Face::Parameter || face == Face::Choice;
        auto fill = face == Face::Program ? p.screen : face == Face::Route ? p.slate
                  : face == Face::Step ? p.rule : parameter ? tint
                  : face == Face::Row || face == Face::Option ? p.rail : p.panel;
        const bool active = getToggleState() && !parameter && face != Face::Option;
        if (active) fill = p.amber;
        if (isEnabled() && !parameter && (hover || down))
            fill = down ? fill.darker(0.13f) : fill.brighter(0.13f);
        const auto foreground = face == Face::Heading ? p.cyan : active || face == Face::Step || parameter ? p.ink
                               : expanded && face == Face::Menu ? p.amber : p.paper;
        const bool muted = !isEnabled() && face != Face::Heading;
        if (muted) g.beginTransparencyLayer(.43f);
        const auto edge = face == Face::Option && getToggleState() ? p.paper
                        : expanded && face == Face::Bank ? p.cyan : p.rule;
        box(g, getLocalBounds(), fill, edge);
        auto r = getLocalBounds().reduced(gap + 1, 1);
        if (trailing.isNotEmpty()) {
            g.setColour(p.cyan);
            retro::text(g, trailing, r.removeFromRight(trailing.length() * 7 + 1), Justification::centredRight);
            r.removeFromRight(gap);
        }
        g.setColour(foreground);
        const bool left = face == Face::Program || face == Face::Bank || face == Face::Row ||
                          face == Face::Choice || face == Face::Heading || face == Face::Option;
        retro::text(g, getButtonText(), r, left ? Justification::centredLeft : Justification::centred,
                    face != Face::Program);
        if (muted) g.endTransparencyLayer();
        if (hasKeyboardFocus(false) && !isMouseOver()) {
            g.setColour(p.amber);
            g.drawRect(getLocalBounds().reduced(2));
        }
    }

    Face face = Face::Key;
    const Palette* palette = &colourPalette;
    juce::Colour tint = colourPalette.cyan;
    juce::String trailing;
    bool expanded = false;
};

class Look final : public juce::LookAndFeel_V4 {
public:
    Palette colours = colourPalette;
    int getSliderThumbRadius(juce::Slider&) override { return 7; }
    int getDefaultScrollbarWidth() override { return 6; }

    void drawLabel(juce::Graphics& g, juce::Label& label) override {
        if (label.isBeingEdited()) return;
        g.setColour(label.findColour(juce::Label::textColourId));
        text(g, label.getText(), label.getLocalBounds(), label.getJustificationType(), true);
    }

    juce::Slider::SliderLayout getSliderLayout(juce::Slider& slider) override {
        return { slider.getLocalBounds().reduced(0, getSliderThumbRadius(slider)), {} };
    }

    void drawLinearSlider(juce::Graphics& g, int, int, int, int, float position, float, float,
                          juce::Slider::SliderStyle, juce::Slider& slider) override {
        const auto r = slider.getLocalBounds();
        const int center = std::lround(r.getWidth() / 2.0);
        const int tickLeft = std::lround((r.getWidth() - 42) / 2.0);
        g.setColour(colours.rule);
        g.fillRect(center - 2, 0, 4, r.getHeight());
        for (int i = 0; i < 7; ++i) {
            const auto y = 7 + std::lround(i * (r.getHeight() - 14) / 6.0);
            g.fillRect(tickLeft, static_cast<int>(y), 7, 1);
            g.fillRect(tickLeft + 35, static_cast<int>(y), 7, 1);
        }
        box(g, {center - 15, juce::roundToInt(position) - 7, 30, 14},
            slider.findColour(juce::Slider::thumbColourId), colours.ink);
    }

    void drawScrollbar(juce::Graphics& g, juce::ScrollBar&, int x, int y, int w, int h,
                       bool vertical, int thumb, int length, bool hover, bool down) override {
        g.setColour(colours.ink);
        g.fillRect(x, y, w, h);
        if (length <= 0) return;
        g.setColour(hover || down ? colours.rule : colours.steel);
        if (vertical) g.fillRect(x + 1, thumb, std::max(1, w - 2), length);
        else g.fillRect(thumb, y + 1, length, std::max(1, h - 2));
    }
};

} // namespace retro
