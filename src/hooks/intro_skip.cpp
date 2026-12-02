#include "hooks/intro_skip.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <atomic>
#include <chrono>
#include <initializer_list>

#include <Windows.h>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp" // IWYU pragma: keep

#include "hooks/hooks.hpp"

namespace hooks {
    namespace {
        using Tag = game::IntroSkipHook;

        // The UI video player's play-with-callbacks (sub_7FFBFD9C22B0). Its only
        // caller is CPlayVideoIntro::opBegin, which completes the operation
        // itself when this returns false, as it does when Bink is unavailable.
        safetyhook::InlineHook g_play_hook;
        // CDriverLegalPrepareLoadingScreenOperation update (sub_7FFBFE24A1A0).
        safetyhook::InlineHook g_legal_hook;

        constexpr const char *logo_video_name = "wd_ubilogo";

        auto is_logo_video(const char *path) -> bool {
            __try {
                return path != nullptr && std::strstr(path, logo_video_name) != nullptr;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        auto detour_play_video(void        *player,
                               const char  *path,
                               std::uint8_t a3,
                               std::uint8_t a4,
                               void        *on_end,
                               char         a6,
                               char         a7,
                               int          a8,
                               char         a9,
                               void        *on_start) -> bool {
            if (registry().config<Tag>().logo_video.get() && is_logo_video(path)) {
                log::get()->info("IntroSkip: skipping {}", path);
                return false;
            }
            return g_play_hook.call<bool>(player, path, a3, a4, on_end, a6, a7, a8, a9, on_start);
        }

        // CDriverUnloadLegalLoadingScreenOperation begin (sub_7FFBFE2305F0).
        safetyhook::InlineHook g_unload_hook;
        // Loading screen manager (qword_7FFC01020008; fade duration float at
        // +4), read from the unload function's rip-relative load.
        std::uintptr_t *g_manager_slot = nullptr;

        // Functions called by the legal update, decoded from its call sites:
        // the loading screen holder (sub_7FFBFDC0AF60, +9), the success result
        // (sub_7FFBFE00E990, +0x96) and the operation's complete
        // (sub_7FFBFDB20D70, +0xA1).
        using GetScreens         = std::uintptr_t (*)();
        using GetResult          = void *(*)();
        using Complete           = void (*)(void *op, void *result);
        GetScreens g_get_screens = nullptr;
        GetResult  g_get_result  = nullptr;
        Complete   g_complete    = nullptr;

        // Fade-out length used instead of the game's 1 s; small but non-zero.
        constexpr float short_fade = 0.01f;

        auto rip_target(std::uintptr_t insn, std::size_t disp_offset, std::size_t length)
            -> std::uintptr_t * {
            std::int32_t disp {};
            std::memcpy(&disp, reinterpret_cast<const void *>(insn + disp_offset), sizeof(disp));
            return reinterpret_cast<std::uintptr_t *>(insn + length +
                                                      static_cast<std::intptr_t>(disp));
        }

        auto has_bytes(std::uintptr_t at, std::initializer_list<std::uint8_t> bytes) -> bool {
            return std::memcmp(reinterpret_cast<const void *>(at), bytes.begin(), bytes.size()) ==
                   0;
        }

        // The game's update waits for the screen to load, then for its 1 s
        // fade-in, then holds it three seconds before completing. This
        // completes the operation on the first update with the screen loaded,
        // using the same check and calls as the original.
        auto screen_loaded() -> bool {
            __try {
                const std::uintptr_t screens = g_get_screens();
                auto                *screen  = *reinterpret_cast<std::uintptr_t **>(screens + 8);
                if (screen == nullptr) {
                    return false;
                }
                using IsLoaded = bool (*)(void *);
                return reinterpret_cast<IsLoaded>(
                    (*reinterpret_cast<std::uintptr_t **>(screen))[8])(screen);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        auto detour_legal_update(void *op) -> void {
            if (registry().config<Tag>().disclaimer.get()) {
                if (screen_loaded()) {
                    log::get()->info("IntroSkip: ending the savegame disclaimer");
                    g_complete(op, g_get_result());
                }
                return;
            }
            g_legal_hook.call(op);
        }

        // CDriverRemoveBlackScreenOperation begin (sub_7FFBFE2310E0).
        safetyhook::InlineHook g_black_hook;
        // Set when the disclaimer unloads: the next fade from black is the one
        // into the press-start screen.
        std::atomic<bool> g_start_fade_pending {false};

        auto shorten_fade() -> void {
            __try {
                const std::uintptr_t manager = *g_manager_slot;
                if (manager != 0) {
                    *reinterpret_cast<float *>(manager + 4) = short_fade;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }

        // Starts the fade-out with the game's 1 s duration; shorten it.
        auto detour_legal_unload(void *op) -> void {
            g_unload_hook.call(op);
            g_start_fade_pending.store(true, std::memory_order_relaxed);
            if (registry().config<Tag>().disclaimer.get()) {
                shorten_fade();
            }
        }

        // Starts a 1 s fade from black on the same manager; shorten only the
        // one right after the disclaimer.
        auto detour_remove_black(void *op) -> void {
            g_black_hook.call(op);
            if (g_start_fade_pending.exchange(false, std::memory_order_relaxed) &&
                registry().config<Tag>().start_fade.get()) {
                shorten_fade();
                log::get()->info("IntroSkip: shortened the fade into the start screen");
            }
        }

        // Operation complete (sub_7FFBFDB20D70): op+0x1C is the state, raised
        // to 2 (succeeded) or 4 (failed); the result's first int is its code.
        safetyhook::InlineHook                g_complete_hook;
        std::chrono::steady_clock::time_point g_start;
        std::chrono::steady_clock::time_point g_last;

        auto op_state(const std::uint8_t *op) -> int {
            __try {
                return *reinterpret_cast<const std::int32_t *>(op + 0x1C);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return -1;
            }
        }

        // vtable +0x08 returns the class info, whose first field is the name;
        // the game's own operation timeout message reads it the same way
        // (sub_7FFBFDB2CFC0). Other slots are real work, never call them.
        auto op_name(const std::uint8_t *op) -> const char * {
            __try {
                const auto *vtable = *reinterpret_cast<const std::uintptr_t *const *>(op);
                using GetClass     = const char *const *(*)(const void *);
                const auto *info   = reinterpret_cast<GetClass>(vtable[1])(op);
                const char *name   = info != nullptr ? *info : nullptr;
                if (name == nullptr) {
                    return "?";
                }
                for (int i = 0; i < 128 && name[i] != 0; ++i) {
                    if (name[i] < 0x20 || name[i] > 0x7E) {
                        return "?";
                    }
                }
                return name;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return "?";
            }
        }

        auto result_code(const void *result) -> int {
            __try {
                return result != nullptr ? *static_cast<const std::int32_t *>(result) : -1;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return -1;
            }
        }

        auto detour_complete(std::uint8_t *op, void *result) -> void {
            const int before = op_state(op);
            g_complete_hook.call(op, result);
            const int after = op_state(op);
            // Updates keep completing finished operations; log the first time.
            if (before >= 2 || after < 2) {
                return;
            }
            using seconds    = std::chrono::duration<double>;
            const auto   now = std::chrono::steady_clock::now();
            const double at  = seconds(now - g_start).count();
            const double dt  = seconds(now - g_last).count();
            g_last           = now;
            log::get()->info("Boot: {:7.2f} s (+{:5.2f} s) {} {} (result {})",
                             at,
                             dt,
                             op_name(op),
                             after == 2 ? "done" : "failed",
                             result_code(result));
        }

        auto
            arm(safetyhook::InlineHook &slot, std::uintptr_t target, void *detour, const char *what)
                -> bool {
            auto result = safetyhook::InlineHook::create(reinterpret_cast<void *>(target), detour);
            if (!result) {
                log::get()->error("IntroSkip: failed to hook {}", what);
                return false;
            }
            slot = std::move(*result);
            return true;
        }
    } // namespace

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        const auto &cfg = registry().config<Tag>();
        bool        any = false;
        if (cfg.logo_video.get() && addrs.play_intro_video.has_value()) {
            any |= arm(g_play_hook,
                       *addrs.play_intro_video,
                       reinterpret_cast<void *>(&detour_play_video),
                       "the intro video player");
        }
        if (cfg.disclaimer.get() && addrs.legal_screen_update.has_value()) {
            const std::uintptr_t fn = *addrs.legal_screen_update;
            if (has_bytes(fn + 0x09, {0xE8}) && has_bytes(fn + 0x96, {0xE8}) &&
                has_bytes(fn + 0xA1, {0xE8})) {
                g_get_screens = reinterpret_cast<GetScreens>(rip_target(fn + 0x09, 1, 5));
                g_get_result  = reinterpret_cast<GetResult>(rip_target(fn + 0x96, 1, 5));
                g_complete    = reinterpret_cast<Complete>(rip_target(fn + 0xA1, 1, 5));
                any |= arm(g_legal_hook,
                           *addrs.legal_screen_update,
                           reinterpret_cast<void *>(&detour_legal_update),
                           "the legal loading screen update");
            } else {
                log::get()->warn("IntroSkip: unexpected code in the legal loading screen update");
            }
        }
        // The start fade is recognised by following the disclaimer's unload,
        // so both settings need the unload hook.
        if ((cfg.disclaimer.get() || cfg.start_fade.get()) &&
            addrs.legal_screen_unload.has_value()) {
            // mov rcx, cs:manager (48 8B 0D disp32) at +7.
            g_manager_slot = rip_target(*addrs.legal_screen_unload + 7, 3, 7);
            any |= arm(g_unload_hook,
                       *addrs.legal_screen_unload,
                       reinterpret_cast<void *>(&detour_legal_unload),
                       "the legal loading screen unload");
            if (cfg.start_fade.get() && g_unload_hook && addrs.remove_black_screen.has_value()) {
                any |= arm(g_black_hook,
                           *addrs.remove_black_screen,
                           reinterpret_cast<void *>(&detour_remove_black),
                           "the fade from black");
            }
        }
        if (cfg.log_boot_steps.get() && addrs.operation_complete.has_value()) {
            g_start = g_last = std::chrono::steady_clock::now();
            any |= arm(g_complete_hook,
                       *addrs.operation_complete,
                       reinterpret_cast<void *>(&detour_complete),
                       "operation complete");
        }
        log::get()->info(
            "IntroSkip: Ubisoft logo {}, savegame disclaimer hold {}, fade-out {}, start screen fade {}",
            g_play_hook ? "skipped" : "kept",
            g_legal_hook ? "skipped" : "kept",
            g_unload_hook && cfg.disclaimer.get() ? "shortened" : "kept",
            g_black_hook ? "shortened" : "kept");
        return any || (!cfg.logo_video.get() && !cfg.disclaimer.get() && !cfg.start_fade.get() &&
                       !cfg.log_boot_steps.get());
    }
} // namespace hooks
