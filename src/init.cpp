#include "init.hpp"

#include <cctype>
#include <cstring>

#include <exception>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>

#include <Windows.h>

#include <mini/ini.h>

#include "logger.hpp" // IWYU pragma: keep

#include "config/file_watcher.hpp"
#include "diagnostics/crash_journal.hpp"
#include "diagnostics/crash_logger.hpp"
#include "diagnostics/crash_report.hpp"
#include "diagnostics/minidump.hpp"
#include "diagnostics/unhandled_filter.hpp"
#include "early/early.hpp"
#include "game/addresses.hpp"
#include "hooks/hooks.hpp"
#include "mem/signatures.hpp"
#include "mem/trampoline_pool.hpp"
#include "plugin_info.hpp"
#include "registry/parsers.hpp"
#include "win32/pe.hpp"

namespace init {
    namespace {
        struct LogSettings {
            bool log_file      = false;
            bool crash_journal = false;
            bool crash_dumps   = false;
        };

        auto is_game_process() -> bool {
            const auto exe = win32::get_module_path(nullptr).filename().string();
            return hooks::detail::ascii_iequal(exe, game::exe_name);
        }

        auto ini_path_for(HMODULE module) -> std::filesystem::path {
            return win32::get_module_path(module).parent_path() /
                   (std::string(plugin::output_name) + ".ini");
        }

        auto read_ini(const std::filesystem::path &path, mINI::INIStructure &ini) -> bool {
            const mINI::INIFile file(path.string());
            return file.read(ini);
        }

        // [Logging] Enabled is the master switch for the .log file. CrashJournal and
        // CrashDumps are independent: each defaults to off and writes nothing unless set.
        auto read_log_settings(const std::filesystem::path &ini_path) -> LogSettings {
            LogSettings        out;
            mINI::INIStructure ini;
            if (!read_ini(ini_path, ini) || !ini.has("Logging")) {
                return out;
            }
            const auto sec      = ini.get("Logging");
            const auto get_bool = [&](const std::string &key) -> bool {
                return sec.has(key) && hooks::default_parser<bool> {}(sec.get(key));
            };
            out.log_file      = get_bool("Enabled");
            out.crash_journal = get_bool("CrashJournal");
            out.crash_dumps   = get_bool("CrashDumps");
            return out;
        }

        void start_logging(const std::filesystem::path &dll_dir, const LogSettings &settings) {
            const auto base_name = std::string(plugin::output_name);
            if (settings.log_file) {
                log::init((dll_dir / (base_name + ".log")).string());
            }
            diagnostics::init_log();
            diagnostics::set_minidumps_enabled(settings.crash_dumps);
            log::get()->info("{} v{} initializing", base_name, plugin::version::string);
            log::get()->info("Logging: log file {}, crash journal {}, crash dumps {}",
                             settings.log_file ? "on" : "off",
                             settings.crash_journal ? "on" : "off",
                             settings.crash_dumps ? "on" : "off");

            // The filter only writes crash reports and dumps; with both disabled there
            // is nothing for it to do, so leave the game's own handler untouched.
            if (settings.log_file || settings.crash_dumps) {
                if (diagnostics::install_unhandled_filter([](EXCEPTION_POINTERS *ep) -> void {
                        diagnostics::log_crash_report(ep, "unhandled exception");
                        diagnostics::write_minidump(ep);
                    })) {
                    log::get()->trace("Unhandled exception filter installed");
                } else {
                    log::get()->warn("Unhandled exception filter: hook failed, crashes in game "
                                     "code get no full report");
                }
            }

            if (const auto &pool = mem::trampoline_pool::main_image_reservation()) {
                log::get()->info("Trampoline pool: {} KiB at 0x{:X}",
                                 mem::trampoline_pool::k_size / 1024,
                                 *pool);
            } else {
                log::get()->warn(
                    "Trampoline pool unavailable ({}); hooks at RIP-relative sites may fail",
                    pool.error());
            }
        }

        void start_crash_journal(const std::filesystem::path &dll_dir, bool enabled) {
            // With the journal off, open() is never called and every journal write is a no-op.
            if (enabled) {
                const auto path = dll_dir / (std::string(plugin::output_name) + ".journal");
                diagnostics::crash_journal::open(path.string());
            }

            const auto prev = diagnostics::crash_journal::read_previous();
            if (enabled && !prev.clean && !prev.hooks_active.empty()) {
                log::get()->warn("Previous session did not shut down cleanly (started {})",
                                 prev.timestamp);
                std::string hook_list;
                for (const auto &h : prev.hooks_active) {
                    if (!hook_list.empty()) {
                        hook_list += ", ";
                    }
                    hook_list += h;
                }
                log::get()->warn("Hooks active at crash: {}", hook_list);
                log::get()->warn("Check the log file from the previous session for crash details");
            }

            diagnostics::crash_journal::write_session_start();
        }

        auto scan_patterns() -> game::Addresses {
            game::Addresses addrs;
            bool            all_found = true;
            const bool asia = game::is_asia_106329();
            const bool vmpless = game::is_vmpless();
            for (const auto &entry : game::scan_entries) {
                auto bytes = asia && !entry.asia_bytes.empty() ? entry.asia_bytes : entry.bytes;
                auto offset = entry.offset;
                if (vmpless && !entry.vmpless_bytes.empty()) {
                    bytes = entry.vmpless_bytes;
                    offset = entry.vmpless_offset;
                }
                auto result = patterns::find_unique(entry.name, bytes, offset);
                if (result) {
                    if (entry.follow_call) {
                        std::int32_t displacement;
                        std::memcpy(&displacement, reinterpret_cast<const void *>(*result + 1),
                                    sizeof(displacement));
                        *result = *result + 5 + displacement;
                    }
                    addrs.*(entry.field) = *result;
                    log::get()->trace("Pattern {}: 0x{:X}", entry.name, *result);
                } else {
                    all_found = false;
                    log::get()->warn("{}", result.error());
                }
            }
            log::get()->info("Pattern scan: {}", all_found ? "all found" : "some missing");
            return addrs;
        }

        void start_watcher(const std::filesystem::path &ini_path) {
            // Runs on the watcher thread, where an escaping exception would terminate the game.
            watcher() = std::make_unique<FileWatcher>(ini_path, [ini_path] -> void {
                try {
                    log::get()->info("INI change detected, reloading...");
                    mINI::INIStructure data;
                    if (read_ini(ini_path, data)) {
                        hooks::registry().reload(data);
                    } else {
                        log::get()->warn("Config reload failed: could not read INI");
                    }
                } catch (const std::exception &e) {
                    log::get()->error("Config reload failed: {}", e.what());
                }
            });
            log::get()->info("File watcher started for {}", ini_path.string());
        }

        void run_impl(HMODULE module, const std::stop_token & /*stop*/) {
            if (!is_game_process()) {
                return;
            }

            const auto ini_path = ini_path_for(module);
            const auto dll_dir  = ini_path.parent_path();

            // Read before anything is created on disk: with everything off this plugin
            // writes no .log, .journal or .dmp files at all.
            const auto log_settings = read_log_settings(ini_path);
            start_logging(dll_dir, log_settings);

            start_crash_journal(dll_dir, log_settings.crash_journal);

            mINI::INIStructure ini;
            if (!read_ini(ini_path, ini)) {
                log::get()->warn("Failed to read INI, using defaults");
            }
            log::get()->trace("INI loaded from {}", ini_path.string());

            const auto addrs = scan_patterns();
            try {
                hooks::registry().install_all(addrs, ini);
            } catch (const std::exception &e) {
                log::get()->critical("install_all failed: {}", e.what());
                return;
            } catch (...) {
                log::get()->critical("install_all failed: unknown exception");
                return;
            }
            log::get()->info("Hook registry initialized");
            diagnostics::crash_journal::write_init_complete();

            start_watcher(ini_path);
        }
    } // namespace

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
    auto watcher() -> std::unique_ptr<FileWatcher> & {
        static std::unique_ptr<FileWatcher> instance;
        return instance;
    }
#pragma clang diagnostic pop

    // Only reads the INI and arms in-process API hooks; the logger does not exist
    // yet, so results are reported later by the SystemDetection registry entry.
    // Disrupt_b64.dll is a static import of watch_dogs.exe and already unpacked
    // here, and the game has not started its engine init yet.
    void early(HMODULE module) {
        if (!is_game_process()) {
            return;
        }

        mINI::INIStructure ini;
        read_ini(ini_path_for(module), ini); // a missing INI leaves the defaults below

        const auto value = [&](const char *section, const char *key, const char *fallback) {
            const auto sec = ini.get(section);
            return sec.has(key) ? sec.get(key) : std::string(fallback);
        };
        const auto get_bool = [&](const char *section, const char *key, const char *fallback) {
            return hooks::default_parser<bool> {}(value(section, key, fallback));
        };

        if (get_bool("Intro Skip", "Enabled", "true")) {
            early::install_intro_skip();
        }
        if (get_bool("Anisotropic Filtering", "Enabled", "true")) {
            early::install_anisotropic_filtering();
        }
        if (get_bool("Flip Model", "Enabled", "true")) {
            early::FlipModelSettings flip;
            flip.allow_tearing = get_bool("Flip Model", "AllowTearing", "true");
            flip.buffer_count =
                hooks::default_parser<int> {}(value("Flip Model", "BufferCount", "0"));
            flip.rebind_targets = get_bool("Flip Model", "RebindRenderTargets", "true");
            flip.frame_generation = get_bool("Frame Generation", "Enabled", "false");
            early::install_flip_model(flip);
        }
        if (get_bool("System Detection", "Enabled", "true")) {
            early::install_system_detection();
        }
        if (get_bool("Job Threads", "Enabled", "false")) {
            early::install_job_threads(
                hooks::default_parser<int> {}(value("Job Threads", "Workers", "8")));
        }
        early::XAudioOptions audio;
        audio.diagnostics = get_bool("Audio Diagnostics", "Enabled", "false");
        audio.surround    = get_bool("Audio Output", "Enabled", "true");
        audio.digital     = get_bool("Audio Output", "DigitalAudioFix", "true");
        auto mode         = value("Audio Output", "SurroundPlacement", "Upmix");
        for (auto &c : mode) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        audio.surround_71 = mode == "side"   ? early::Surround71::side
                            : mode == "back" ? early::Surround71::back
                            : mode == "both" ? early::Surround71::both
                                             : early::Surround71::upmix;
        early::install_xaudio(audio);

        // Game-data edits, served from memory as the game reads patch1.
        gamedata::Features data;
        data.towers       = get_bool("Tower Fast Travel", "Enabled", "false");
        data.events       = get_bool("Street Events", "Enabled", "false");
        const bool crowds = get_bool("Population Density", "Enabled", "false");
        data.parked_cars  = crowds && get_bool("Population Density", "ParkedCars", "true");
        data.civilians    = crowds && get_bool("Population Density", "Civilians", "true");
        data.traffic      = crowds && get_bool("Population Density", "Traffic", "true");
        data.system_keys  = get_bool("Buyable System Keys", "Enabled", "false");
        data.ragdoll      = get_bool("Ragdoll Damage", "Enabled", "true");
        data.stealth_walk = get_bool("Stealth Walk", "Enabled", "true");
        data.phone_zoom   = get_bool("Respawn Animation", "Enabled", "true");
        data.puddle_ripples = get_bool("Puddle Ripples", "Enabled", "true");
        data.takedown_dof   = get_bool("Takedown Depth of Field", "Enabled", "false");
        early::install_game_data(module, data);
    }

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wlanguage-extension-token"
    void run(HMODULE module, const std::stop_token &stop) {
        __try {
            run_impl(module, stop);
        } __except (diagnostics::install_fault_filter(GetExceptionInformation(), "init")) {
            log::get()->critical("Fatal exception during init — plugin disabled");
        }
    }
#pragma clang diagnostic pop
} // namespace init
