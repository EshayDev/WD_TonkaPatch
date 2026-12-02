#pragma once

#include <cstddef>
#include <cstdint>

#include <array>
#include <optional>
#include <string_view>
#include <tuple>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"
#include "registry/ini_field.hpp"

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
                                         &Addrs::legal_screen_update,
                                         &Addrs::legal_screen_unload,
                                         &Addrs::operation_complete,
                                         &Addrs::remove_black_screen};

        struct Config : config_base<Config> {
            // Don't play the Ubisoft logo video.
            ini_field<bool> logo_video {"Intro Skip", "UbisoftLogo", true};
            // Leave the savegame disclaimer as soon as it has loaded, without its
            // fade-in, three-second hold or fade-out.
            ini_field<bool> disclaimer {"Intro Skip", "SavegameDisclaimer", true};
            // Cut the 1 s fade from black into the press-start screen that
            // follows the disclaimer. Fades after loading screens are untouched.
            ini_field<bool> start_fade {"Intro Skip", "StartScreenFade", true};
            // Diagnostics: log each game operation (boot steps, loads) as it
            // completes, with its time since startup.
            ini_field<bool> log_boot_steps {"Intro Skip", "LogBootSteps", false};

            static constexpr std::size_t field_count = 4;
            static constexpr auto        field_ptrs  = std::tuple {&Config::logo_video,
                                                                   &Config::disclaimer,
                                                                   &Config::start_fade,
                                                                   &Config::log_boot_steps};
        };

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
