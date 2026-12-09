#pragma once

#include "larc_retro_style.hpp"
#include <vector>

namespace retro {

inline int pixel(double value) { return static_cast<int>(std::floor(value + .5)); }

struct TimeScale {
    static constexpr double early = 1000;
    double duration;
    bool seconds;
    double compression;
    double lateSpan;

    TimeScale(double lastEvent, double minimum)
        : duration(std::max(lastEvent, minimum)), seconds(duration >= 2000),
          compression([](double end) {
              const auto t = std::clamp((end - early) / 2000, 0.0, 1.0);
              return t * t * (3 - 2 * t);
          }(duration)), lateSpan(duration > early ? std::log1p((duration - early) / early) : 0) {}

    double position(double time) const {
        time = std::clamp(time, 0.0, duration);
        const auto linear = time / duration;
        if (duration <= early) return linear;
        const auto compressed = time <= early ? time / (3 * early)
            : 1.0 / 3 + (2.0 / 3) * std::log1p((time - early) / early) / lateSpan;
        return linear + (compressed - linear) * compression;
    }

    int xAt(double time, int width, int left = 0, int right = 0) const {
        return pixel(left + (width - 1 - left - right) * position(time));
    }

    std::vector<double> ticks() const {
        std::vector<double> result{0};
        if (duration <= early) {
            for (int i = 1; i <= 4; ++i) result.push_back(duration * i / 4);
            return result;
        }
        const auto earlyWidth = position(early);
        if (earlyWidth >= .84) result.insert(result.end(), {250, 500, 750, early});
        else result.insert(result.end(), {500, early});
        const auto lastInterior = seconds ? .82 : .76;
        if (earlyWidth > lastInterior) return result;
        const auto precision = std::pow(10.0, std::floor(std::log10((duration - early) / 8)));
        for (const double fraction : {1.0 / 3, 2.0 / 3}) {
            const auto ideal = early * std::exp(fraction * lateSpan);
            const auto magnitude = std::pow(10.0, std::floor(std::log10(ideal)));
            double nice = 0;
            for (const double step : {1., 1.25, 1.5, 2., 2.5, 3., 4., 5., 6., 7.5, 8., 10.})
                if (std::abs(step * magnitude - ideal) < std::abs(nice - ideal)) nice = step * magnitude;
            const auto time = std::abs(position(nice) - position(ideal)) < .08
                ? nice : pixel(ideal / precision) * precision;
            const auto x = position(time);
            if (x - position(result.back()) >= .09 && x <= lastInterior) result.push_back(time);
        }
        result.push_back(duration);
        return result;
    }
};

inline void plotGrid(juce::Graphics& g, juce::Rectangle<int> r, const Palette& p) {
    g.setColour(p.ink);
    g.fillRect(r);
    g.setColour(p.rail);
    for (int x = r.getX() + 16; x < r.getRight(); x += 16) g.fillRect(x, r.getY(), 1, r.getHeight());
    for (int y = r.getY() + 16; y < r.getBottom(); y += 16) g.fillRect(r.getX(), y, r.getWidth(), 1);
}

inline void drawTimeAxis(juce::Graphics& g, juce::Rectangle<int> r, const TimeScale& scale,
                         const Palette& p, int left = 0, int right = 0) {
    g.setColour(p.slate);
    g.fillRect(r.getX(), r.getY(), r.getWidth(), 1);
    g.setColour(p.rule);
    const auto ticks = scale.ticks();
    for (std::size_t i = 0; i < ticks.size(); ++i) {
        const auto number = scale.seconds ? ticks[i] / 1000 : ticks[i];
        auto label = !scale.seconds && scale.duration >= 1000
            ? juce::String(pixel(number)) : juce::String(number, 2).trimCharactersAtEnd("0").trimCharactersAtEnd(".");
        const auto last = i + 1 == ticks.size();
        if (last) label += scale.seconds ? " s" : " ms";
        const int width = label.length() * 7;
        auto x = scale.xAt(ticks[i], r.getWidth(), left, right);
        if (i == 0) x = std::max(gap, left);
        else if (last) x = std::min(x, r.getWidth() - std::max(gap, right)) - width;
        else x -= width / 2;
        text(g, label, {r.getX() + x, r.getY() + 1, width + 1, lineHeight}, Justification::centredLeft);
    }
}

using Onset = std::array<std::pair<double, double>, 5>;

inline Onset reverbOnset(unsigned shape, double spread) {
    struct Shape { unsigned word; double start, rise, hold, shoulder, shoulderHold, level; };
    static constexpr Shape table[]{
        {8, 1, 0, 0, 0, 0, 1},
        {64, .18, .55, .2, 0, 0, 1},
        {128, .12, .7, .28, .28, .2, .65},
        {255, .04, 1.55, .32, 0, 0, 1},
    };
    Onset onset;
    if (shape <= 8 || spread <= 0) {
        onset.fill({0, 1});
        return onset;
    }
    const auto upper = std::lower_bound(std::begin(table), std::end(table), std::min(shape, 255u),
                                       [](Shape s, unsigned word) { return s.word < word; });
    const auto lower = upper - 1;
    const auto blend = (std::min(shape, 255u) - lower->word) / static_cast<double>(upper->word - lower->word);
    const auto interpolate = [&](double Shape::* member) {
        return std::lerp(lower->*member, upper->*member, blend);
    };
    const auto span = spread * std::min(1.0, (shape - 8) / 56.0);
    const auto peak = span * interpolate(&Shape::rise);
    const auto hold = peak + span * interpolate(&Shape::hold);
    const auto shoulder = hold + span * interpolate(&Shape::shoulder);
    const auto level = interpolate(&Shape::level);
    const auto end = shoulder + span * interpolate(&Shape::shoulderHold);
    return {{{0, interpolate(&Shape::start)}, {peak, 1}, {hold, 1}, {shoulder, level}, {end, level}}};
}

inline void paintTail(juce::Graphics& g, juce::Rectangle<int> area, const Onset& onset, int end,
                      double peak, double diffusion, bool continues, juce::Colour colour) {
    static constexpr int dither[4][4]{{0,8,2,10},{12,4,14,6},{3,11,1,9},{15,7,13,5}};
    constexpr int cell = 2;
    const auto [decayStart, decayLevel] = onset.back();
    const auto start = static_cast<int>(onset.front().first);
    const int baseline = area.getBottom() - 8;
    const auto density = .36 + .64 * diffusion;
    const auto slope = continues ? .8 : 1.;
    std::size_t segment = 0;
    g.setColour(colour);
    for (int column = start / cell; column * cell < end; ++column) {
        const int x = std::max(start, column * cell);
        const int width = std::min(end, (column + 1) * cell) - x;
        const auto progress = std::max(0.0, (x - decayStart) / (end - decayStart));
        auto level = decayLevel * (1 - slope * progress);
        if (x < decayStart) {
            while (x >= onset[segment + 1].first) ++segment;
            const auto [from, fromLevel] = onset[segment];
            const auto [to, toLevel] = onset[segment + 1];
            auto t = (x - from) / (to - from);
            if (toLevel > fromLevel) t = t * t * (3 - 2 * t);
            level = std::lerp(fromLevel, toLevel, t);
        }
        const auto rows = pixel(peak * level / cell);
        if (rows <= 0) continue;
        const auto fade = std::max(0.0, (progress - .6) / .4);
        const auto threshold = static_cast<int>(std::ceil(16 * density * (1 - .94 * fade)));
        if (threshold == 16) {
            g.fillRect(area.getX() + x, baseline - rows * cell, width, rows * cell);
            continue;
        }
        for (int row = 0; row < rows; ++row)
            if (dither[row % 4][column % 4] < threshold)
                g.fillRect(area.getX() + x, baseline - (row + 1) * cell, width, cell);
    }
}

} // namespace retro
