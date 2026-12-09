// Pause menu ambient music, ported from NexusTools ("Fix pause menu ambient
// music", Sad Gamers).
//
// Opening the pause menu (sub_7FFBFE3E6860(menu)) pauses the game, then turns on
// the pause-menu audio state 62A594A7h (sub_7FFBFD640480(audio, on, both,
// state, force)). The mixer only acts on it while the game runs, so the state is
// recorded but its music never starts (forcing it through while paused does not
// start the music either). Turn the state on while the game still runs and open
// the menu at the next game update, as NexusTools does; the menu's own call then
// sees it on, and closing the menu turns it off.
#include "hooks/pause_music.hpp"

#include <cstring>

#include <atomic>
#include <optional>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp"

#include "hooks/gameplay_update.hpp"
#include "hooks/hooks.hpp"
#include "mem/inline_hook.hpp"

namespace hooks {
    namespace {
        using Tag = game::PauseMusicHook;

        constexpr std::uint32_t  kPauseMenuState = 0x62A594A7;
        constexpr std::uintptr_t kMenuOpen       = 0x320; // byte, menu already open

        using AudioStateSet = char(__fastcall *)(std::uintptr_t audio, char on, char both,
                                                 std::uint32_t state, char force);

        safetyhook::InlineHook    g_hook;
        AudioStateSet             g_set_state = nullptr;
        const std::uintptr_t     *g_audio     = nullptr;
        std::atomic<bool>         g_ready {false};
        std::atomic<bool>         g_deferred {false};

        // A menu open waiting for the next game update (game thread only).
        struct PendingOpen {
            std::uintptr_t menu, a2, a3, audio;
        };
        std::optional<PendingOpen> g_pending;
        bool                       g_running = false;

        auto menu_open(std::uintptr_t menu) -> bool {
            return *reinterpret_cast<const std::uint8_t *>(menu + kMenuOpen) != 0;
        }

        void open_menu(const PendingOpen &open) {
            g_running = true;
            g_hook.call<void>(open.menu, open.a2, open.a3);
            g_running = false;
            if (!menu_open(open.menu)) {
                // The menu refused to open; take the music back off.
                g_set_state(open.audio, 0, 1, kPauseMenuState, 0);
            }
        }

        void __fastcall detour_open(std::uintptr_t menu, std::uintptr_t a2, std::uintptr_t a3) {
            if (g_running || g_pending) {
                if (!g_running) {
                    return; // already queued for the next update
                }
                g_hook.call<void>(menu, a2, a3);
                return;
            }
            const auto audio = *g_audio;
            if (!g_ready.load(std::memory_order_acquire) || menu_open(menu) || audio == 0 ||
                !registry().enabled<Tag>()) {
                g_hook.call<void>(menu, a2, a3);
                return;
            }
            // The game is still running here, so the mixer takes the change.
            g_set_state(audio, 1, 1, kPauseMenuState, 0);
            const PendingOpen open {menu, a2, a3, audio};
            if (g_deferred.load(std::memory_order_acquire)) {
                g_pending = open;
            } else {
                open_menu(open);
            }
        }
    } // namespace

    namespace pause_music {
        void update() {
            if (g_pending) {
                const auto open = *g_pending;
                g_pending.reset();
                open_menu(open);
            }
        }
    } // namespace pause_music

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        g_set_state = reinterpret_cast<AudioStateSet>(*addrs.audio_state_set);
        // mov rcx, [rip+disp32]
        const auto ref = *addrs.audio_manager_ref;
        std::int32_t disp;
        std::memcpy(&disp, reinterpret_cast<const void *>(ref + 3), sizeof(disp));
        g_audio = reinterpret_cast<const std::uintptr_t *>(ref + 7 + disp);
        if (!mem::arm_inline(g_hook, reinterpret_cast<void *>(*addrs.pause_menu_open),
                             reinterpret_cast<void *>(&detour_open))) {
            log::get()->error("PauseMusic: could not hook the pause menu");
            return false;
        }
        g_deferred.store(addrs.gameplay_update && gameplay_update::install(*addrs.gameplay_update),
                         std::memory_order_release);
        if (!g_deferred.load()) {
            log::get()->warn("PauseMusic: no game update hook, opening the menu without a delay");
        }
        g_ready.store(true, std::memory_order_release);
        log::get()->info("PauseMusic: pause menu music starts with the menu (live toggle)");
        return true;
    }
} // namespace hooks
