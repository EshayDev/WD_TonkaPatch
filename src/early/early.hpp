#pragma once

#include <cstdint>

#include <atomic>

#include <Windows.h>

#include "mem/signatures.hpp"

// Hooks armed from DllMain, before the game's own code runs. The logger does
// not exist yet at that point, so each keeps its state here and a registry
// entry (hooks/early_status.cpp) reports it once logging is up.
namespace early {
    // Lyall's intro skips, armed before engine startup.
    void install_intro_skip();

    enum class FrameGeneration { off, dlss, fsr, xess };
    struct FlipModelSettings {
        bool enabled        = true;
        bool allow_tearing  = true;
        int  buffer_count   = 0;
        bool rebind_targets = true;
        FrameGeneration frame_generation = FrameGeneration::off;
    };

    struct FlipModelState {
        std::atomic<FrameGeneration> frame_generation {FrameGeneration::off};
        std::atomic<FrameGeneration> requested {FrameGeneration::off};
        bool                       configured = false; // [Flip Model] Enabled
        std::atomic<bool>          armed {false};      // factory vtable patched
        std::atomic<bool>          tearing_supported {false};
        std::atomic<std::uint32_t> chains_created {0}; // swap chains seen
        std::atomic<std::uint32_t> chains_forced {0};  // turned into flip model
    };

    auto flip_model_state() -> FlipModelState &;
    void install_flip_model(const FlipModelSettings &settings);

    struct SystemDetectionState {
        bool                       configured = false;
        bool                       armed      = false;
        std::atomic<std::uint32_t> intercepted {0};
    };

    auto system_detection_state() -> SystemDetectionState &;

    struct JobThreadsState {
        bool          configured = false; // [Job Threads] Enabled
        bool          armed      = false; // default request patched
        std::uint32_t workers    = 4;
        char          error[160] {}; // scan failure, for the registry entry
    };

    inline constexpr const char *job_worker_pattern =
        "C6 80 9C 00 00 00 01 48 8B 84 24 B0 01 00 00 C7 80 A0 00 00 00 04 00 00 00";
    auto find_job_worker_default() -> std::expected<std::uintptr_t, std::string>;

    auto job_threads_state() -> JobThreadsState &;
    // Raises the engine's CJobScheduler2 worker request (game: 4).
    void install_job_threads(int workers);
    // Hooks LoadLibraryA so that the game's load of systemdetection64.dll
    // returns this plugin, which exports the same two functions.
    void install_system_detection();

    // Where the 5.1 mix's surround pair goes on a 7.1 output. upmix steers
    // each sound between side and back by where the game panned it
    // (early/upmix.hpp).
    enum class Surround71 : std::uint8_t { side, back, both, upmix };

    struct XAudioOptions {
        bool       diagnostics = false; // [Audio Diagnostics] Enabled
        bool       surround    = false; // [Audio Output] Enabled
        bool       digital     = false; // [Audio Output] DigitalAudioFix
        Surround71 surround_71 = Surround71::upmix;
    };

    struct XAudioState {
        XAudioOptions              options;
        bool                       armed = false;
        std::atomic<std::uint32_t> instances {0};
        std::atomic<bool>          digital_armed {false};
        std::atomic<std::uint32_t> digital_formats {0};
        // The game's main mastering voice, once opened at the device's width.
        std::atomic<std::uint32_t> widened_channels {0};
        std::atomic<std::uint32_t> widened_mask {0};
        std::atomic<std::uint32_t> matrices_applied {0};
        std::atomic<bool>          upmixing {false};
        std::atomic<std::uint32_t> upmixed_buffers {0};
    };

    auto xaudio_state() -> XAudioState &;

    // Hooks the game's XAudio2 2.7 instances. With diagnostics on it logs
    // voices and output matrices; with surround on it opens the game's 5.1
    // mastering voice at the device's channel count and sets a proper
    // 5.1 -> device matrix.
    void install_xaudio(const XAudioOptions &options);
} // namespace early
