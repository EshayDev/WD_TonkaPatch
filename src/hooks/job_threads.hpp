#pragma once

#include <cstdint>

#include <array>
#include <optional>
#include <string_view>

#include "game/addresses.hpp"
#include "registry/config_base.hpp"
#include "registry/hook_traits.hpp"

// Frame job worker count. CJobScheduler2 starts
// min(request, max(2, logical cores - 4)) workers; the engine requests 4.
// The frame's jobs, Present included, run on these workers. Patched early
// (early/job_threads.cpp); this entry only reports it.
namespace game {
    struct JobThreadsHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::JobThreadsHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "JobThreads";
        static constexpr std::string_view section            = "Job Threads";
        static constexpr bool             enabled_by_default = false;

        static constexpr auto required_patterns = std::array<PatternField, 0> {};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};
        using Config                            = empty_config;

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
