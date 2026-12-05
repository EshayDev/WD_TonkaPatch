#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

namespace game {
    struct MouseInputHook {};
    struct DisableAimAssistHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::MouseInputHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "MouseInput";
        static constexpr std::string_view section            = "Mouse Input";
        static constexpr bool             enabled_by_default = true;

        static constexpr auto required_patterns =
            std::array<PatternField, 3> {&Addrs::mouse_acceleration_call,
                                         &Addrs::camera_input_clamp,
                                         &Addrs::driving_mouse_deadzone};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};
        using Config                            = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };

    template<>
    struct HookTraits<game::DisableAimAssistHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "DisableAimAssist";
        static constexpr std::string_view section            = "Disable Aim Assist";
        static constexpr bool             enabled_by_default = false;

        static constexpr auto required_patterns =
            std::array<PatternField, 1> {&Addrs::prepare_aim_assist_targets};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};
        using Config                            = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
