#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

namespace game {
    struct UlcWeaponsHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::UlcWeaponsHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;
        static constexpr std::string_view                  name               = "UlcWeapons";
        static constexpr std::string_view                  section            = "ULC Weapons";
        static constexpr bool                              enabled_by_default = true;
        static constexpr auto                              required_patterns =
            std::array<PatternField, 4> {&Addrs::gameplay_update,
                                         &Addrs::local_player_context_call,
                                         &Addrs::add_access_id,
                                         &Addrs::has_access_id};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};
        using Config                            = empty_config;
        static auto install(const Addrs &addrs) -> bool;
    };

    namespace ulc_weapons {
        void update(std::uint64_t now);
    } // namespace ulc_weapons
} // namespace hooks
