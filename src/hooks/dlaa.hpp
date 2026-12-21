#pragma once

#include <cctype>
#include <cstdint>

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"
#include "registry/ini_field.hpp"

// All providers can schedule a single-sample resolve without selecting TXAA.
namespace game {
    struct DlaaHook {};
} // namespace game

namespace hooks {
    enum class Upscaler { off, dlss, fsr, xess };
    struct upscaler_parser {
        static auto operator()(const std::string &value) -> Upscaler {
            const auto s = detail::trim(value);
            if (detail::ascii_iequal(s, "DLSS"))
                return Upscaler::dlss;
            if (detail::ascii_iequal(s, "FSR"))
                return Upscaler::fsr;
            if (detail::ascii_iequal(s, "XeSS"))
                return Upscaler::xess;
            return Upscaler::off;
        }
    };
    enum class DlssMode {
        off,
        native,
        ultra_quality_plus,
        ultra_quality,
        quality,
        balanced,
        performance,
        ultra_performance
    };
    struct dlss_mode_parser {
        static auto operator()(const std::string &value) -> DlssMode {
            const auto s = detail::trim(value);
            if (detail::ascii_iequal(s, "DLAA") || detail::ascii_iequal(s, "Native"))
                return DlssMode::native;
            if (detail::ascii_iequal(s, "Ultra Quality Plus"))
                return DlssMode::ultra_quality_plus;
            if (detail::ascii_iequal(s, "Ultra Quality"))
                return DlssMode::ultra_quality;
            if (detail::ascii_iequal(s, "Quality"))
                return DlssMode::quality;
            if (detail::ascii_iequal(s, "Balanced"))
                return DlssMode::balanced;
            if (detail::ascii_iequal(s, "Performance"))
                return DlssMode::performance;
            if (detail::ascii_iequal(s, "Ultra Performance"))
                return DlssMode::ultra_performance;
            return DlssMode::off;
        }
    };

    // DLSS render preset: a letter (J, K, ...) or the NGX enum value; 0 lets DLSS choose.
    struct dlss_preset_parser {
        static auto operator()(const std::string &s) -> int {
            const std::string_view sv = detail::trim(s);
            if (sv.size() == 1 && std::isalpha(static_cast<unsigned char>(sv[0])) != 0) {
                return std::toupper(static_cast<unsigned char>(sv[0])) - 'A' + 1;
            }
            if (detail::ascii_iequal(sv, "default")) {
                return 0;
            }
            return default_parser<int> {}(s);
        }
    };

    // Auto (-1), or a boolean (0 / 1).
    struct auto_bool_parser {
        static auto operator()(const std::string &s) -> int {
            const std::string_view sv = detail::trim(s);
            if (detail::ascii_iequal(sv, "auto")) {
                return -1;
            }
            return default_parser<bool> {}(std::string(sv)) ? 1 : 0;
        }
    };

    template<>
    struct HookTraits<game::DlaaHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name    = "Upscaling";
        static constexpr std::string_view section = "Upscaling";
        static constexpr bool install_when_disabled = true;

        // The resolve hooks exports of the unprotected TXAA DLL; the camera
        // hook for sub-pixel jitter is optional (without it DLAA runs unjittered).
        static constexpr auto required_patterns = std::array<PatternField, 0> {};
        static constexpr auto optional_patterns =
            std::array<PatternField, 10> {&Addrs::velocity_gate,
                                         &Addrs::execute_resolve,
                                         &Addrs::output_scaling,
                                         &Addrs::camera_projection_built,
                                         &Addrs::scene_camera_setup,
                                         &Addrs::scene_camera_build,
                                         &Addrs::msaa_mode,
                                         &Addrs::resolve_stage,
                                         &Addrs::resolve_job,
                                         &Addrs::txaa_params};

        struct Config : config_base<Config> {
            ini_field<Upscaler, upscaler_parser>  method {section, "Method", Upscaler::off};
            ini_field<DlssMode, dlss_mode_parser> mode {section, "Mode", DlssMode::quality};

            // Preserve old DLSS presets and debug overrides without changing the user's INI.
            void load_all(mINI::INIStructure &ini) {
                if (ini.has("Upscaling") || !ini.has("DLSS"))
                    return config_base<Config>::load_all(ini);
                mINI::INIStructure converted;
                auto &old = converted["Upscaling"];
                old = ini.get("DLSS");
                old["Method"] = old.has("Mode") ? "DLSS" : "Off";
                config_base<Config>::load_all(converted);
            }

            auto selected_mode() const -> DlssMode {
                const auto provider = method.get();
                const auto quality  = mode.get();
                if (provider != Upscaler::xess &&
                    (quality == DlssMode::ultra_quality || quality == DlssMode::ultra_quality_plus))
                    return DlssMode::off;
                return provider == Upscaler::off ? DlssMode::off : quality;
            }
            // DLSS render preset letter: K (transformer, default) or J.
            ini_field<int, dlss_preset_parser> preset {section, "Preset", 11};
            // Reversed depth buffer (near = 1): Auto reads it from the camera matrix.
            ini_field<int, auto_bool_parser> depth_inverted {section, "DepthInverted", -1};
            // Depth to NDC z for the camera matrices TXAA is given: z = d * scale + bias.
            ini_field<float> depth_scale {section, "DepthScale", 1.0F};
            ini_field<float> depth_bias {section, "DepthBias", 0.0F};

            // Sub-pixel camera jitter (Halton 2,3), so DLAA can resolve detail
            // smaller than a pixel.
            ini_field<bool> jitter {section, "Jitter", true};
            // Length of the jitter sequence; DLSS wants at least 8 for DLAA.
            ini_field<int> jitter_phases {section, "JitterPhases", 16};
            // Jitter size in pixels (1.0 = the whole pixel).
            ini_field<float> jitter_scale {section, "JitterScale", 1.0F};

            ini_field<bool> no_msaa {section, "NoMsaa", true};
            // Motion vectors for moving objects from the game's velocity
            // G-buffer target; camera motion only when off.
            ini_field<bool> object_motion {section, "ObjectMotion", true};
            // F9 dumps the velocity target and motion inputs (diagnostic).
            ini_field<bool>              velocity_dump {section, "VelocityDump", false};
            static constexpr std::size_t field_count = 12;
            static constexpr auto        field_ptrs  = std::tuple {&Config::method,
                                                                   &Config::mode,
                                                                   &Config::preset,
                                                                   &Config::depth_inverted,
                                                                   &Config::depth_scale,
                                                                   &Config::depth_bias,
                                                                   &Config::jitter,
                                                                   &Config::jitter_phases,
                                                                   &Config::jitter_scale,
                                                                   &Config::no_msaa,
                                                                   &Config::object_motion,
                                                                   &Config::velocity_dump};
        };

        static auto enabled_from_config(const Config &cfg) -> bool {
            return cfg.selected_mode() != DlssMode::off;
        }

        static void reload();
        static void on_reload(const Config &) { reload(); }
        static void end_native_capture();
        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
