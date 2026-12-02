#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

namespace game {
    struct UltrawideHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::UltrawideHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "Ultrawide";
        static constexpr std::string_view section            = "Ultrawide";
        static constexpr bool             enabled_by_default = true;

        // The HUD compensations must accompany the camera correction.
        static constexpr auto required_patterns =
            std::array<PatternField, 8> {&Addrs::active_resolution,
                                         &Addrs::camera_fov,
                                         &Addrs::phone_fov,
                                         &Addrs::interaction_fov,
                                         &Addrs::weapon_wheel_position,
                                         &Addrs::weapon_wheel_fov,
                                         &Addrs::minimap_icon_scale,
                                         &Addrs::minimap_position};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};
        using Config                            = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
