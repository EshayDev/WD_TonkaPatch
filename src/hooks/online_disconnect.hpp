#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"
#include "registry/ini_field.hpp"

namespace game {
    struct OnlineDisconnectHook {};
} // namespace game

namespace hooks {
    struct disconnect_hotkey_parser {
        static auto operator()(const std::string &text) -> int;
    };

    template<>
    struct HookTraits<game::OnlineDisconnectHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "OnlineDisconnect";
        static constexpr std::string_view section            = "Online Disconnect";
        static constexpr bool             enabled_by_default = true;
        static constexpr auto             required_patterns =
            std::array<PatternField, 2> {&Addrs::gameplay_update, &Addrs::udp_receive_complete};
        static constexpr auto optional_patterns =
            std::to_array<PatternField>({&Addrs::portal_availability,
                                         &Addrs::invasion_victim,
                                         &Addrs::phone_message,
                                         &Addrs::reward_session_state});

        struct Config : config_base<Config> {
            ini_field<int, disconnect_hotkey_parser> hotkey {section, "Hotkey", VK_F10};
            ini_field<bool>                          invasion_alert {section, "InvasionAlert", true};
            static constexpr std::size_t             field_count = 2;
            static constexpr auto                    field_ptrs =
                std::tuple {&Config::hotkey, &Config::invasion_alert};
        };

        static auto install(const Addrs &addrs) -> bool;
    };

    namespace online_disconnect {
        void update(std::uint64_t now);
    } // namespace online_disconnect
} // namespace hooks
