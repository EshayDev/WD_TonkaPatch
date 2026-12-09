#pragma once

#include <cstddef>
#include <cstdint>

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"
#include "registry/ini_field.hpp"

// Restores the impulse trigger rumble the PC version computes and then drops.
//
// CCameraShakeAndPadRumbleComponent plays four curves per effect (HF, LF and one
// per trigger) and passes all four strengths to the pad driver, whose XInput
// implementation ignores the trigger pair. XInput can't reach those motors, so
// all four go through Windows.Gaming.Input while it has a gamepad.
namespace game {
    struct ImpulseTriggersHook {};
} // namespace game

namespace hooks {
    struct trigger_strength_parser {
        static auto operator()(const std::string &value) -> float {
            return std::clamp(detail::parse_finite(value).value_or(1.0f), 0.0f, 4.0f);
        }
    };

    template<>
    struct HookTraits<game::ImpulseTriggersHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "ImpulseTriggers";
        static constexpr std::string_view section            = "Impulse Triggers";
        static constexpr bool             enabled_by_default = true;

        static constexpr auto required_patterns =
            std::array<PatternField, 1> {&Addrs::pad_set_vibration};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};

        struct Config : config_base<Config> {
            ini_field<float, trigger_strength_parser> strength {
                "Impulse Triggers", "Strength", 1.0f};
            static constexpr std::size_t field_count = 1;
            static constexpr auto        field_ptrs  = std::tuple {&Config::strength};
        };

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
