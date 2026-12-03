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

namespace game {
    struct HbaoIntensityHook {};
} // namespace game

namespace hooks {
    struct hbao_intensity_parser {
        static auto operator()(const std::string &value) -> float {
            return std::clamp(detail::parse_finite(value).value_or(2.0f), 0.0f, 4.0f);
        }
    };

    template<>
    struct HookTraits<game::HbaoIntensityHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;
        static constexpr std::string_view                  name               = "HbaoIntensity";
        static constexpr std::string_view                  section            = "HBAO+ Intensity";
        static constexpr bool                              enabled_by_default = true;
        // This hook scans the loaded GFSDK_SSAO library, not the game image.
        static constexpr auto required_patterns = std::array<PatternField, 0> {};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};

        struct Config : config_base<Config> {
            ini_field<float, hbao_intensity_parser> intensity {
                "HBAO+ Intensity", "Intensity", 2.0f};
            static constexpr std::size_t field_count = 1;
            static constexpr auto        field_ptrs  = std::tuple {&Config::intensity};
        };
        static auto install(const Addrs &addrs) -> bool;
        static void on_reload(const Config &config);
    };
} // namespace hooks
