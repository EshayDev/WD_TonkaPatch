#include "hooks/background_play.hpp"

#include <cstdint>

#include <atomic>
#include <utility>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp"

#include "hooks/hooks.hpp"
#include "mem/hook.hpp"
#include "mem/inline_hook.hpp"

namespace hooks {
    namespace {
        using Tag = game::BackgroundPlayHook;

        mem::MidHook      g_pause_hook;
        std::atomic<bool> g_reported {false};

        struct SkipAutomaticPause {
            static constexpr std::string_view name = "BackgroundPlay";

            void operator()(mem::Registers &regs) const {
                if (!registry().enabled<Tag>()) {
                    return;
                }

                // CDriverGame update (RVA 1032940): a pending focus check at
                // +1C2h gates the test of the window-active byte at +1C1h.
                // This JNZ skips the automatic pause-menu request when active.
                // Take it even when inactive, leaving both state bytes intact.
                constexpr std::uintptr_t zero_flag = 1U << 6;
                const bool               inactive  = (regs.rflags & zero_flag) != 0;
                regs.rflags &= ~zero_flag;

                if (inactive && !g_reported.exchange(true, std::memory_order_relaxed)) {
                    log::get()->info("BackgroundPlay: suppressed the focus-loss pause request");
                }
            }
        };

        // Losing focus disables every input driver (+11h). The mouse driver then
        // skips its update, so its last movement (+2Ch, +30h) and held buttons
        // (+38h..+3Fh) stay active: normally hidden by the pause menu. Let it run
        // until they clear; its own failed-read path sends the releases.
        safetyhook::InlineHook g_mouse_hook;

        auto mouse_active(const std::uint8_t *driver) -> bool {
            const auto *move = reinterpret_cast<const float *>(driver + 0x2C);
            if (move[0] != 0.0F || move[1] != 0.0F) {
                return true;
            }
            for (int i = 0; i < 8; ++i) {
                if (driver[0x38 + i] != 0) {
                    return true;
                }
            }
            return false;
        }

        void detour_mouse_update(std::uint8_t *driver, void *events) {
            const bool release =
                driver[0x11] == 0 && registry().enabled<Tag>() && mouse_active(driver);
            if (release) {
                driver[0x11] = 1;
            }
            g_mouse_hook.call<void>(driver, events);
            if (release) {
                driver[0x11] = 0;
            }
        }
    } // namespace

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        auto hook = mem::make_hook<SkipAutomaticPause>(*addrs.focus_loss_pause);
        if (!hook) {
            log::get()->error("BackgroundPlay: {}", hook.error());
            return false;
        }
        g_pause_hook = std::move(*hook);
        if (!addrs.mouse_driver_update ||
            !mem::arm_inline(g_mouse_hook,
                             reinterpret_cast<void *>(*addrs.mouse_driver_update),
                             reinterpret_cast<void *>(&detour_mouse_update))) {
            log::get()->warn("BackgroundPlay: mouse input may stick after losing focus");
        }
        log::get()->info("BackgroundPlay: automatic pause on focus loss disabled (live toggle)");
        return true;
    }
} // namespace hooks
