#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

// Replaces the menu cursor the UI draws (a Fire UI clip, moved once per game
// frame) with a Windows cursor using the game's own texture. It moves at the
// mouse's rate whatever the frame time. The clip stays hidden, and the UI's
// mouse events carry the Windows cursor's position, so the menus hit-test
// where the arrow points.
namespace game {
    struct HardwareCursorHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::HardwareCursorHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "HardwareCursor";
        static constexpr std::string_view section            = "Hardware Cursor";
        static constexpr bool             enabled_by_default = true;

        static constexpr auto required_patterns =
            std::array<PatternField, 3> {&Addrs::ui_cursor_set_visible,
                                         &Addrs::ui_cursor_get_position,
                                         &Addrs::ui_mouse_event};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};
        using Config                            = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
