#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

namespace game {
    struct GunBlowbackHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::GunBlowbackHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "GunBlowback";
        static constexpr std::string_view section            = "Gun Blowback";
        static constexpr bool             enabled_by_default = true;

        static constexpr auto required_patterns = std::array<PatternField, 6> {
            &Addrs::blowback_update,      &Addrs::blowback_bone_call, &Addrs::bone_resolve,
            &Addrs::weapon_holder_update, &Addrs::weapon_clip_ammo,   &Addrs::weapon_fire_mode};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};
        using Config                            = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
