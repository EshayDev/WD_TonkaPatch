#include <chrono>
#include <filesystem>
#include <memory>
#include <thread>

#include <Windows.h>
#include <mini/ini.h>

#include "config/file_watcher.hpp"
#include "early/game_data.hpp"
#include "game/addresses.hpp"
#include "hooks/tower_fast_travel.hpp"
#include "logger.hpp"
#include "registry/parsers.hpp"
#include "win32/pe.hpp"

namespace {
    std::unique_ptr<FileWatcher> g_watcher;

    auto ini_path(HMODULE module) -> std::filesystem::path {
        auto path = win32::get_module_path(module).replace_extension(".ini");
        // Keep customized settings from a pre-split install without writing either INI.
        return std::filesystem::exists(path) ? path : path.parent_path() / "WD_TonkaPatch.ini";
    }

    auto read_ini(const std::filesystem::path &path) -> mINI::INIStructure {
        mINI::INIStructure ini;
        mINI::INIFile(path.string()).read(ini);
        return ini;
    }

    void arm(HMODULE module, const mINI::INIStructure &ini) {
        const auto get_bool = [&](const char *section, const char *key, const char *fallback) {
            const auto sec = ini.get(section);
            return hooks::default_parser<bool> {}(sec.has(key) ? sec.get(key) : fallback);
        };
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
        data.bedbug_floor   = get_bool("Bedbug Floor", "Enabled", "true");
        early::install_game_data(module, data);
    }

    void report_data() {
        const auto &st = early::game_data_state();
        if (!st.configured) {
            log::get()->info("GameData: no data features enabled, patch1 is read unchanged");
            return;
        }
        std::string features;
        for (const auto &f : st.features.names()) {
            features += features.empty() ? f : ", " + f;
        }
        if (!st.armed) {
            log::get()->error("GameData: {} not applied: {}", features, st.message);
            return;
        }
        log::get()->info("GameData: enabled {}", features);
        // The edits are built on a background thread; report once it is done.
        std::thread([] -> void {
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
    }

    DWORD WINAPI start(void *arg) {
        try {
            const auto module = static_cast<HMODULE>(arg);
            const auto path = ini_path(module);
            const auto ini = read_ini(path);
            if (hooks::default_parser<bool> {}(ini.get("Logging").get("Enabled"))) {
                log::init(win32::get_module_path(module).replace_extension(".log").string());
            }
            report_data();
            if (early::game_data_state().features.towers) {
                hooks::tower_fast_travel::configure(ini);
                hooks::tower_fast_travel::connect(path.parent_path() / "WD_TonkaPatch.asi");
                g_watcher = std::make_unique<FileWatcher>(path, [path] {
                    try {
                        mINI::INIStructure changed;
                        if (mINI::INIFile(path.string()).read(changed)) {
                            hooks::tower_fast_travel::configure(changed);
                        }
                    } catch (const std::exception &e) {
                        log::get()->warn("TowerFastTravel: config reload failed: {}", e.what());
                    }
                });
            }
        } catch (const std::exception &e) {
            log::get()->error("GameData: initialization failed: {}", e.what());
        }
        return 0;
    }
} // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) {
        return TRUE;
    }
    DisableThreadLibraryCalls(module);
    try {
        if (!hooks::detail::ascii_iequal(win32::get_module_path(nullptr).filename().string(), game::exe_name)) {
            return TRUE;
        }
        // File hooks and game-thread callbacks live for the rest of the process.
        HMODULE pinned {};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                reinterpret_cast<LPCWSTR>(&start), &pinned)) {
            return FALSE;
        }
        arm(module, read_ini(ini_path(module)));
        if (auto worker = CreateThread(nullptr, 0, &start, module, 0, nullptr)) {
            CloseHandle(worker);
        }
    } catch (const std::exception &) {
        return FALSE;
    }
    return TRUE;
}
