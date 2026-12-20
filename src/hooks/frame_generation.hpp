#pragma once

#include <cstddef>
#include <cstdint>

#include <array>
#include <optional>
#include <string_view>
#include <tuple>

#include "early/early.hpp"
#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"
#include "registry/ini_field.hpp"

// Frame Generation. The D3D12 swap chain it runs on is set up with the
// game's swap chain (flip_model.cpp, proxy_present.cpp); this hook runs Reflex
// or XeLL at the start of each game frame and finds the HUD pass.
namespace game {
    struct FrameGenerationHook {};
} // namespace game

namespace hooks {
    struct frame_generation_parser {
        static auto operator()(const std::string &value) -> early::FrameGeneration {
            const auto mode = detail::trim(value);
            using FG = early::FrameGeneration;
            if (detail::ascii_iequal(mode, "FSR"))
                return FG::fsr;
            if (detail::ascii_iequal(mode, "XeSS"))
                return FG::xess;
            if (detail::ascii_iequal(mode, "DLSS"))
                return FG::dlss;
            return FG::off;
        }
    };
    template<>
    struct HookTraits<game::FrameGenerationHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "FrameGeneration";
        static constexpr std::string_view section            = "Frame Generation";
        static constexpr bool             enabled_by_default = false;

        static constexpr auto required_patterns =
            std::array<PatternField, 1> {&Addrs::frame_kick_call};
        static constexpr auto optional_patterns = std::array<PatternField, 2> {&Addrs::pass_begin, &Addrs::execute_resolve};

        struct Config : config_base<Config> {
            ini_field<early::FrameGeneration, frame_generation_parser> mode {
                section, "Mode", early::FrameGeneration::off};
            void load_all(mINI::INIStructure &ini) {
                config_base<Config>::load_all(ini);
                const auto sec = ini.get("Frame Generation");
                if (!sec.has("Mode") && default_parser<bool> {}(sec.get("Enabled")))
                    mode.store(early::FrameGeneration::dlss);
            }
            // Generate frames; off still presents through D3D12 (live, to compare).
            ini_field<bool> generate {"Frame Generation", "Generate", true};
            // Zero leaves DLSS-G to Reflex and paces FSR and XeSS against the display.
            // Negative values disable the additional software limiter.
            ini_field<float> base_fps_cap {"Frame Generation", "BaseFpsCap", 0.0F};
            // Which use of the back buffer in a frame the HUD is drawn in; the
            // picture before it is the HUD-less one. 0 = automatic for FSR and XeSS, none for DLSS-G.
            ini_field<int> hud_pass {"Frame Generation", "HudPass", 0};
            // Save the back buffer at each use and log the frame's passes.
            ini_field<bool> hud_dump {"Frame Generation", "HudDump", false};

            // Hand a frame to the presenter only once the GPU has drawn it.
            ini_field<bool> wait_for_gpu {"Frame Generation", "WaitForGpu", false};

            static constexpr std::size_t field_count = 6;
            static constexpr auto        field_ptrs  = std::tuple {&Config::mode,
                                                                   &Config::generate,
                                                                   &Config::base_fps_cap,
                                                                   &Config::hud_pass,
                                                                   &Config::hud_dump,
                                                                   &Config::wait_for_gpu};
        };

        // Keep the main loop and HUD hooks ready between providers.
        static auto enabled_from_config(const Config &) -> bool {
            return early::flip_model_state().configured;
        }
        static void on_reload(const Config &cfg) {
            early::flip_model_state().requested.store(cfg.mode.get());
        }
        static auto install(const Addrs &addrs) -> bool;
    };

    namespace frame_generation {
        auto in_hud_pass() -> bool;
        // At each of the game's Presents; logs the frame's passes if asked to.
        void frame_presented(bool log_passes);
        // A menu that stops the game is up (pause, map, progress, online contracts).
        auto in_menu() -> bool;
    } // namespace frame_generation
} // namespace hooks
