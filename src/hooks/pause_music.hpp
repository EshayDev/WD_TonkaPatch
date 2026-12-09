#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

namespace game {
    struct PauseMusicHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::PauseMusicHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "PauseMusic";
        static constexpr std::string_view section            = "Pause Menu Music";
        static constexpr bool             enabled_by_default = true;

        static constexpr auto required_patterns = std::array<PatternField, 3> {
            &Addrs::pause_menu_open, &Addrs::audio_state_set, &Addrs::audio_manager_ref};
        static constexpr auto optional_patterns = std::array<PatternField, 1> {&Addrs::gameplay_update};
        using Config                            = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };

    namespace pause_music {
        // Opens a pause menu deferred from the previous game update.
        void update();
    } // namespace pause_music
} // namespace hooks
