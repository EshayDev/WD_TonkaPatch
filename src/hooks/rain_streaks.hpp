#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

namespace game {
    struct RainHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::RainHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "RainStreaks";
        static constexpr std::string_view section            = "Rain Streaks";
        static constexpr bool             enabled_by_default = true;

        static constexpr auto required_patterns =
            std::array<PatternField, 1> {&Addrs::rain_frame_time};
        static constexpr auto optional_patterns =
            std::array<PatternField, 4> {&Addrs::rain_draw_constants,
                                         &Addrs::rain_splashes_advanced,
                                         &Addrs::rain_splash_gate,
                                         &Addrs::rain_ripple_time};
        using Config = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
