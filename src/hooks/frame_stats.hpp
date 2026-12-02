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

struct ID3D11Device;

// Diagnostics for stutter: frame times from Present to Present, and what the
// frame spent creating D3D11 resources and shaders. Logs every spike with its
// breakdown and a summary at a fixed interval. Changes nothing in the game.
// Fed by the Flip Model hooks (Present and device creation), so it needs them.
namespace game {
    struct FrameStatsHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::FrameStatsHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "FrameStats";
        static constexpr std::string_view section            = "Frame Stats";
        static constexpr bool             enabled_by_default = false;

        static constexpr auto required_patterns = std::array<PatternField, 0> {};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};

        struct Config : config_base<Config> {
            // A frame is a spike when it takes this many times the running
            // median frame time, and at least SpikeMinMs.
            ini_field<float> spike_factor {"Frame Stats", "SpikeFactor", 2.0f};
            ini_field<float> spike_min_ms {"Frame Stats", "SpikeMinMs", 25.0f};
            // Seconds between summary lines; 0 turns them off.
            ini_field<int> summary_seconds {"Frame Stats", "SummarySeconds", 30};
            // Sample every thread in the game about every millisecond and
            // log, for each spike and summary, what the busy and presenting
            // threads were doing.
            ini_field<bool> sampler {"Frame Stats", "Sampler", true};
            // How many call chains to list per thread in each spike.
            ini_field<int> sampler_top_n {"Frame Stats", "SamplerTopN", 4};
            // Group buffer creation cost by caller and descriptor class.
            ini_field<bool> buffer_details {"Frame Stats", "BufferDetails", false};

            static constexpr std::size_t field_count = 6;
            static constexpr auto        field_ptrs  = std::tuple {&Config::spike_factor,
                                                                   &Config::spike_min_ms,
                                                                   &Config::summary_seconds,
                                                                   &Config::sampler,
                                                                   &Config::sampler_top_n,
                                                                   &Config::buffer_details};
        };

        static auto install(const Addrs &addrs) -> bool;
    };

    namespace frame_stats {
        // Called by the Flip Model hooks.
        void attach_device(ID3D11Device *dev);
        void present_begin();
        void present_end();

        // Sampling profiler (frame_sampler.cpp).
        namespace sampler {
            void start(int top_n);
            void set_present_thread(unsigned long tid);
            // Report the samples between two QPC times, after a spike (ms is
            // the frame time) or for a summary (ms is the window length).
            void queue(std::int64_t t0, std::int64_t t1, double ms, bool spike);
        } // namespace sampler
    } // namespace frame_stats
} // namespace hooks
