#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

// The online library (Storm) finds this PC's LAN address by resolving the
// computer name and taking the first IPv4 address outside a few reserved
// ranges. Windows lists those in adapter order, so a Hyper-V, WSL,
// VirtualBox or VPN adapter can come first; that address is then advertised
// to other players and peer-to-peer connections fail. This puts the address
// of the adapter Windows routes internet traffic through first, by hooking
// ws2_32's getaddrinfo for lookups of the computer name (the game's own call
// site sits behind a VMProtect import stub and crashed when patched).
namespace game {
    struct NetworkAdapterHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::NetworkAdapterHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "NetworkAdapter";
        static constexpr std::string_view section            = "Network Adapter";
        static constexpr bool             enabled_by_default = true;

        static constexpr auto required_patterns = std::array<PatternField, 0> {};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};
        using Config                            = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
