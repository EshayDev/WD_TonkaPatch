#include "hooks/early_status.hpp"

#include <chrono>
#include <string>
#include <thread>

#include "logger.hpp" // IWYU pragma: keep

#include "early/early.hpp"
#include "sysdetect/gear.hpp"

namespace hooks {
    auto HookTraits<game::DigitalAudioHook>::install(const Addrs & /*addrs*/) -> bool {
        const auto &state = early::xaudio_state();
        if (!state.armed) {
            log::get()->error("DigitalAudio: could not hook CoCreateInstance");
            return false;
        }
        log::get()->info(
            "DigitalAudio: digital-output compatibility enabled, WASAPI hooks {}, {} formats corrected",
            state.digital_armed.load() ? "armed" : "awaiting endpoint enumeration",
            state.digital_formats.load());
        return true;
    }

    auto HookTraits<game::SystemDetectionHook>::install(const Addrs & /*addrs*/) -> bool {
        const auto &st = early::system_detection_state();
        if (!st.configured) {
            log::get()->info("SystemDetection: disabled, the game loads systemdetection64.dll");
            return true;
        }
        if (!st.armed) {
            log::get()->error("SystemDetection: could not hook LoadLibraryA");
            return false;
        }
        log::get()->info("SystemDetection: armed, systemdetection64.dll is answered in-process");

        // The game loads the DLL during engine init; report what it got afterwards.
        std::thread([] -> void {
            auto n = 0U;
            auto s = sysdetect::Summary {};
            for (int i = 0; i < 240 && (n == 0 || s.cpu_name == nullptr); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                n = early::system_detection_state().intercepted.load();
                s = sysdetect::summary();
            }
            if (n == 0 || s.cpu_name == nullptr) {
                log::get()->warn("SystemDetection: the game has not loaded systemdetection64.dll "
                                 "({} load(s) intercepted)",
                                 n);
                return;
            }
            log::get()->info("SystemDetection: {} load(s) intercepted", n);
            log::get()->info("SystemDetection: CPU {} ({} cores, {} threads), RAM {} MiB",
                             s.cpu_name,
                             s.cores,
                             s.logical_processors,
                             s.ram_bytes >> 20);
            log::get()->info("SystemDetection: {} adapter(s), first {} with {} MiB, {} display "
                             "modes",
                             s.adapters,
                             s.gpu_name,
                             s.vram_bytes >> 20,
                             s.primary_modes);
        }).detach();
        return true;
    }

    auto HookTraits<game::AudioDiagnosticsHook>::install(const Addrs & /*addrs*/) -> bool {
        const auto &st = early::xaudio_state();
        if (!st.options.diagnostics) {
            log::get()->info("AudioDiagnostics: disabled");
            return true;
        }
        if (!st.armed) {
            log::get()->error("AudioDiagnostics: could not hook CoCreateInstance");
            return false;
        }
        log::get()->info("AudioDiagnostics: armed, {} XAudio2 instance(s) so far",
                         st.instances.load());
        return true;
    }

    auto HookTraits<game::SurroundOutputHook>::install(const Addrs & /*addrs*/) -> bool {
        const auto &st = early::xaudio_state();
        if (!st.options.surround) {
            log::get()->info("SurroundOutput: disabled, the game mixes to a fixed 5.1 layout");
            return true;
        }
        if (!st.armed) {
            log::get()->error("SurroundOutput: could not hook CoCreateInstance");
            return false;
        }
        const char *mode =
            st.options.surround_71 == early::Surround71::back    ? "back speakers"
            : st.options.surround_71 == early::Surround71::both  ? "side and back speakers"
            : st.options.surround_71 == early::Surround71::upmix ? "side or back speakers, "
                                                                   "steered per sound"
                                                                 : "side speakers";
        log::get()->info("SurroundOutput: armed, 7.1 surrounds go to the {}", mode);
        return true;
    }

    auto HookTraits<game::GameDataHook>::install(const Addrs & /*addrs*/) -> bool {
        const auto &st = early::game_data_state();
        if (!st.configured) {
            log::get()->info("GameData: no data features enabled, patch1 is read unchanged");
            return true;
        }
        std::string features;
        for (const auto &f : st.features.names()) {
            features += features.empty() ? f : ", " + f;
        }
        if (!st.armed) {
            log::get()->error("GameData: {} not applied: {}", features, st.message);
            return false;
        }
        log::get()->info("GameData: enabled {}", features);
        // The edits are built on a background thread; report once it is done.
        std::thread([features] -> void {
            const auto &s = early::game_data_state();
            for (int i = 0; i < 600 && s.status.load() == early::GameDataState::pending; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            switch (s.status.load()) {
                case early::GameDataState::ready:
                    log::get()->info("GameData: {} edited resources ready in {} ms{}",
                                     s.resources,
                                     s.build_ms,
                                     s.from_cache ? " (from cache)" : "");
                    break;
                case early::GameDataState::failed:
                    log::get()->error("GameData: not applied, the game reads its own data: {}",
                                      s.message);
                    return;
                default:
                    log::get()->warn("GameData: build still running after 60 s");
                    return;
            }
            for (int i = 0; i < 1200 && s.opens.load() == 0; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            log::get()->info("GameData: {} patch1 handle(s) virtualized, {} read(s) served",
                             s.opens.load(),
                             s.served_reads.load());
        }).detach();
        return true;
    }
} // namespace hooks
