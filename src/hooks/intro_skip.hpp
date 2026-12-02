#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

// Skips the boot intro without touching the video or UI files: the Ubisoft
// logo video (CPlayVideoIntro) and the savegame disclaimer (the legal loading
// screen held by CDriverLegalPrepareLoadingScreenOperation).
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
        static constexpr auto optional_patterns =
            std::array<PatternField, 5> {&Addrs::play_intro_video,
                                         &Addrs::disclaimer_resource,
                                         &Addrs::legal_screen_update,
                                         &Addrs::legal_screen_unload,
                                         &Addrs::remove_black_screen};

        using Config = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
