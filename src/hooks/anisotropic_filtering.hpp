#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

namespace game {
    struct AnisotropicFilteringHook {};
} // namespace game

namespace early {
    void install_anisotropic_filtering();
}

namespace hooks {
    template<>
    struct HookTraits<game::AnisotropicFilteringHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "AnisotropicFiltering";
        static constexpr std::string_view section            = "Anisotropic Filtering";
        static constexpr bool             enabled_by_default = true;

        // Armed synchronously from init::early, before any samplers are made.
        static constexpr auto required_patterns = std::array<PatternField, 0> {};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};
        using Config                            = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
