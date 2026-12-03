#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

namespace game {
    struct CoatPhysicsHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::CoatPhysicsHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "CoatPhysics";
        static constexpr std::string_view section            = "Coat Physics";
        static constexpr bool             enabled_by_default = true;

        static constexpr auto required_patterns = std::array<PatternField, 3> {
            &Addrs::cloth_step, &Addrs::cloth_pose_call, &Addrs::secondary_motion_compensation};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};
        using Config                            = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
