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

namespace game {
    struct OnlineRewardsHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::OnlineRewardsHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;
        static constexpr std::string_view                  name               = "OnlineRewards";
        static constexpr std::string_view                  section            = "Online Rewards";
        static constexpr bool                              enabled_by_default = false;
        static constexpr auto required_patterns = std::to_array<PatternField>({
            &Addrs::gameplay_update,
            &Addrs::local_player_context_call,
            &Addrs::has_access_id,
            &Addrs::reward_session_state,
            &Addrs::reward_is_multiplayer,
            &Addrs::reward_player_progression,
            &Addrs::notoriety_perks_refresh,
            &Addrs::notoriety_perk_eligibility,
            &Addrs::execute_reward_list,
            &Addrs::player_awards_service,
            &Addrs::award_achievement,
            &Addrs::tracking_stat,
            &Addrs::reward_node_state,
            &Addrs::progression_tree_clear,
            &Addrs::notoriety_ui_bar,
            &Addrs::notoriety_ui_detail,
        });
        static constexpr auto optional_patterns =
            std::array<PatternField, 1> {&Addrs::reward_list_event};

        struct Config : config_base<Config> {
            ini_field<bool>              notoriety {section, "NotorietySkills", true};
            ini_field<bool>              contracts {section, "ContractRewards", true};
            ini_field<bool>              achievements {section, "Achievements", true};
            static constexpr std::size_t field_count = 3;
            static constexpr auto        field_ptrs =
                std::tuple {&Config::notoriety, &Config::contracts, &Config::achievements};
        };
        static auto install(const Addrs &addrs) -> bool;
    };

    namespace online_rewards {
        void update(std::uint64_t now);
    } // namespace online_rewards
} // namespace hooks
