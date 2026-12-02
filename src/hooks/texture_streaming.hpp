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

// Texture streaming uploads (stutter fix). When a streamed texture gains mip
// levels, the game takes a staging texture of the mip's size from a pool,
// maps it, copies the mip in and copies it on to the GPU texture. The mapped
// staging memory is write-combined and every page of it faults in again on
// each Map (about 4 ms per MB), which put 0.6-1.4 s of upload time into every
// 30 s of driving. DirectUpload hands the upload no staging texture, so the
// game takes its own fallback, UpdateSubresource, which writes into the
// driver's already-mapped upload memory.
namespace game {
    struct TextureStreamingHook {};
} // namespace game

namespace hooks {
    template<>
    struct HookTraits<game::TextureStreamingHook> {
        using Addrs        = game::Addresses;
        using PatternField = std::optional<std::uintptr_t> Addrs::*;

        static constexpr std::string_view name               = "TextureStreaming";
        static constexpr std::string_view section            = "Texture Streaming";
        static constexpr bool             enabled_by_default = true;

        static constexpr auto required_patterns =
            std::array<PatternField, 2> {&Addrs::texture_mip_upload, &Addrs::staging_acquire};
        static constexpr auto optional_patterns = std::array<PatternField, 0> {};

        struct Config : config_base<Config> {
            // Upload mips with UpdateSubresource instead of a mapped staging
            // texture.
            ini_field<bool> direct_upload {"Texture Streaming", "DirectUpload", true};
            // Diagnostics: log every upload that takes at least SlowUploadMs
            // and a summary every 30 s.
            ini_field<bool>  log_uploads {"Texture Streaming", "LogUploads", false};
            ini_field<float> slow_ms {"Texture Streaming", "SlowUploadMs", 4.0f};

            static constexpr std::size_t field_count = 3;
            static constexpr auto        field_ptrs =
                std::tuple {&Config::direct_upload, &Config::log_uploads, &Config::slow_ms};
        };

        static auto install(const Addrs &addrs) -> bool;
    };
} // namespace hooks
