#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

namespace game {
    struct TowerFastTravelHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::TowerFastTravelHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;
        static constexpr std::string_view                  name               = "TowerFastTravel";
        static constexpr std::string_view                  section            = "Tower Fast Travel";
        static constexpr bool                              enabled_by_default = false;
        static constexpr auto                              required_patterns =
            std::array<PatternField, 6> {&Addrs::gameplay_update,
                                         &Addrs::local_player_context_call,
                                         &Addrs::entity_reference,
                                         &Addrs::inventory_item_count,
                                         &Addrs::map_point_event,
                                         &Addrs::map_marker_popup};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};
        using Config                            = empty_config;
        static auto install(const Addrs &addrs) -> bool;
    };

    namespace tower_fast_travel {
        void update(std::uint64_t now);
    }
} // namespace hooks
