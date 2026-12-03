#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

namespace game {
    struct ReveredVigilanteHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::ReveredVigilanteHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;
        static constexpr std::string_view                  name               = "ReveredVigilante";
        static constexpr std::string_view                  section            = "Revered Vigilante";
        static constexpr bool                              enabled_by_default = false;
        static constexpr auto                              required_patterns =
            std::array<PatternField, 1> {&Addrs::reputation_incident_delta};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};
        using Config                            = empty_config;
        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
