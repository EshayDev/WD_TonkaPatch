#include "hooks/background_play.hpp"

#include <cstdint>

#include <atomic>
#include <utility>

#include "logger.hpp"

#include "hooks/hooks.hpp"
#include "mem/hook.hpp"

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
    } // namespace

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        auto hook = mem::make_hook<SkipAutomaticPause>(*addrs.focus_loss_pause);
        if (!hook) {
            log::get()->error("BackgroundPlay: {}", hook.error());
            return false;
        }
        g_pause_hook = std::move(*hook);
        log::get()->info("BackgroundPlay: automatic pause on focus loss disabled (live toggle)");
        return true;
    }
} // namespace hooks
