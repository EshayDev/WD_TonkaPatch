#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

// Skips the Ubisoft logo and savegame disclaimer before engine startup,
// without changing the video or UI files. Requires a restart to toggle.
namespace game {
    struct IntroSkipHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::IntroSkipHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "IntroSkip";
        static constexpr std::string_view section            = "Intro Skip";
        static constexpr bool             enabled_by_default = true;

        static constexpr auto required_patterns = std::array<PatternField, 0> {};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};

        using Config = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
