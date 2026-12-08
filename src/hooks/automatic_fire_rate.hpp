#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

namespace game {
    struct AutomaticFireRateHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::AutomaticFireRateHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "AutomaticFireRate";
        static constexpr std::string_view section            = "Automatic Fire Rate";
        static constexpr bool             enabled_by_default = true;

        static constexpr auto required_patterns = std::array<PatternField, 3> {
            &Addrs::fire_interval_gate, &Addrs::shot_completed, &Addrs::held_fire_call};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};
        using Config                            = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
