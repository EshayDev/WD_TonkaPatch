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

// Forces flip-model presentation. The game creates a legacy blt-model swap
// chain, which in borderless mode is composed by DWM ("Composed: Copy with GPU
// GDI"): no VRR, no tearing, and frame pacing locked to the compositor. Flip
// model lets borderless reach Independent Flip, the same path as exclusive
// fullscreen. Ported from RogueFlip (AC Rogue).
namespace game {
    struct FlipModelHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::FlipModelHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "FlipModel";
        static constexpr std::string_view section            = "Flip Model";
        static constexpr bool             enabled_by_default = true;

        // Hooks DXGI and D3D11 entry points; vtables and game code stay intact.
        static constexpr auto required_patterns = std::array<PatternField, 0> {};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};

        struct Config : config_base<Config> {
            // Create the swap chain with ALLOW_TEARING and use it for uncapped
            // presents while borderless, so VRR works below the refresh rate.
            ini_field<bool> allow_tearing {"Flip Model", "AllowTearing", true};
            // 0 = the game's buffer count (at least 2), otherwise 2..16.
            ini_field<int> buffer_count {"Flip Model", "BufferCount", 0};
            // Re-bind the game's render targets after Present; flip model unbinds the back buffer.
            ini_field<bool> rebind_targets {"Flip Model", "RebindRenderTargets", true};

            static constexpr std::size_t field_count = 3;
            static constexpr auto        field_ptrs =
                std::tuple {&Config::allow_tearing, &Config::buffer_count, &Config::rebind_targets};
        };

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
