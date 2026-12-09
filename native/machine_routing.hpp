#pragma once

#include <cstdint>

namespace lex480 {

// Legacy Single keeps the published program and automation behavior of saved projects.
enum class Configuration : std::uint8_t { Legacy, Single, StereoSplit, MonoSplit, Cascade, CascadeReverse };
enum class Monitor : std::uint8_t { Main, Aux, Mix };

constexpr bool dual(Configuration mode) noexcept { return mode >= Configuration::StereoSplit; }
constexpr bool split(Configuration mode) noexcept {
    return mode == Configuration::StereoSplit || mode == Configuration::MonoSplit;
}
constexpr bool cascaded(Configuration mode) noexcept {
    return mode == Configuration::Cascade || mode == Configuration::CascadeReverse;
}
constexpr unsigned latency(Configuration mode) noexcept { return cascaded(mode) ? 2 : 1; }

struct Routing {
    Configuration mode = Configuration::Legacy;
    Monitor monitor = Monitor::Main;
    std::uint8_t focus = 0;
    std::uint8_t reserved = 0;

    constexpr bool valid() const noexcept {
        return mode <= Configuration::CascadeReverse && monitor <= Monitor::Mix && focus <= 1 && reserved == 0;
    }
};

} // namespace lex480
