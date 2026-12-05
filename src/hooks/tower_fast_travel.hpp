#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>
#include <tuple>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"
#include "registry/ini_field.hpp"

#include "hooks/online_disconnect.hpp"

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
        struct Config : config_base<Config> {
            // Logs the local player's position, for choosing arrival points.
            ini_field<int, disconnect_hotkey_parser> capture_key {section, "CaptureKey", 0};
            static constexpr std::size_t             field_count = 1;
            static constexpr auto field_ptrs = std::tuple {&Config::capture_key};
        };
        static auto install(const Addrs &addrs) -> bool;
    };

    namespace tower_fast_travel {
        void update(std::uint64_t now);
    }
} // namespace hooks
