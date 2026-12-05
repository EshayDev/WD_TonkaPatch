#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

// The system detection replacement is armed from DllMain (see early.hpp) and
// configured by [System Detection] Enabled. This registry entry only reports
// its state once the logger is running.
namespace game {
    struct SystemDetectionHook {};
    struct AudioDiagnosticsHook {};
    struct SurroundOutputHook {};
    struct DigitalAudioHook {};
    struct GameDataHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::DigitalAudioHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;
        static constexpr std::string_view                  name        = "DigitalAudio";
        static constexpr std::string_view                  section     = "Audio Output";
        static constexpr std::string_view                  enabled_key = "DigitalAudioFix";
        static constexpr auto required_patterns = std::array<PatternField, 0> {};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};
        using Config                            = empty_config;
        static auto install(const Addrs &addrs) -> bool;
    };

    template<>
    struct HookTraits<game::SystemDetectionHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name    = "SystemDetection";
        static constexpr std::string_view section = "System Detection";

        static constexpr auto required_patterns = std::array<PatternField, 0> {};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};

        using Config = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };

    template<>
    struct HookTraits<game::AudioDiagnosticsHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name    = "AudioDiagnostics";
        static constexpr std::string_view section = "Audio Diagnostics";

        static constexpr auto required_patterns = std::array<PatternField, 0> {};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};

        using Config = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
    template<>
    struct HookTraits<game::SurroundOutputHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name    = "SurroundOutput";
        static constexpr std::string_view section = "Audio Output";

        static constexpr auto required_patterns = std::array<PatternField, 0> {};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};

        using Config = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };

    // Reports the game-data edits (early/game_data.cpp). Each feature has its
    // own INI section, read at launch; this entry has none and is always on.
    template<>
    struct HookTraits<game::GameDataHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name    = "GameData";
        static constexpr std::string_view section = "";

        static constexpr auto required_patterns = std::array<PatternField, 0> {};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};

        using Config = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
