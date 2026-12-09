#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

namespace game {
    struct BackgroundPlayHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::BackgroundPlayHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "BackgroundPlay";
        static constexpr std::string_view section            = "Disable Pause on Focus Loss";
        static constexpr bool             enabled_by_default = true;

        static constexpr auto required_patterns =
            std::array<PatternField, 1> {&Addrs::focus_loss_pause};
        static constexpr auto optional_patterns =
            std::array<PatternField, 1> {&Addrs::mouse_driver_update};
        using Config = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
