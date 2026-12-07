#include "hooks/intro_skip.hpp"

#include <cstdint>
#include <cstring>

#include <atomic>
#include <utility>

#include "logger.hpp"

#include "early/early.hpp"
#include "game/addresses.hpp"
#include "mem/hook.hpp"
#include "mem/protect.hpp"
#include "mem/signatures.hpp"
#include "mem/write.hpp"

namespace {
    // WatchDogsFix by Lyall (MIT, copyright 2025 Lyall). Force the logo's
    // existing skip branch, and suppress the savegame disclaimer FEU entry.
    // Both must be installed before engine startup, not after the full scan.
    constexpr std::string_view logo_pattern =
        "84 C0 0F 84 ? ? ? ? 48 8B 0D ? ? ? ? 45 33 D2 4C 8D 05 ? ? ? ?";
    constexpr std::string_view disclaimer_pattern =
        "41 8B 04 24 44 88 AF DD 00 00 00 48 89 9F E0 00 00 00 89 87 D8 00 00 00 0F B6 84 24";

    constexpr std::string_view disclaimer_wait_pattern =
        "48 8B 48 08 48 8B 01 FF 50 40 84 C0 0F 84 ? ? ? ? F3 0F 10 4B 68 0F 2F 0D";

    constexpr std::string_view disclaimer_fade_pattern =
        "48 83 EC 28 0F 57 C9 48 8B 0D ? ? ? ? 0F 28 D9 0F 28 D1 E8 ? ? ? ? 48 8B 0D ? ? ? ? B2 01 E8 ? ? ? ? 48 8B 0D ? ? ? ? F3 0F 10 0D ? ? ? ? E8";
    constexpr std::string_view start_fade_pattern =
        "33 D2 48 8B CB E8 ? ? ? ? 48 8B CB F3 0F 10 0D ? ? ? ? E8 ? ? ? ? 48 8B CB 48 83 C4 20 5B E9";

    // A positive duration avoids the fade manager's division by zero.
    constexpr float   short_fade = 0.01f;
    mem::MidHook      g_disclaimer_fade_hook;
    mem::MidHook      g_start_fade_hook;
    char              g_disclaimer_fade_error[256] {};
    char              g_start_fade_error[256] {};
    std::atomic<bool> g_disclaimer_faded {false};
    std::atomic<bool> g_start_fade_pending {false};

    struct ShortenDisclaimerFade {
        static constexpr std::string_view name = "IntroSkipDisclaimerFade";
        void                              operator()(mem::Registers &regs) const {
            if (!g_disclaimer_faded.exchange(true, std::memory_order_relaxed)) {
                regs.xmm1.f32[0] = short_fade;
                g_start_fade_pending.store(true, std::memory_order_relaxed);
            }
        }
    };

    struct ShortenStartFade {
        static constexpr std::string_view name = "IntroSkipStartFade";
        void                              operator()(mem::Registers &regs) const {
            // This operation also runs on later loads. Only change the first
            // invocation following the disclaimer's fade-out.
            if (g_start_fade_pending.exchange(false, std::memory_order_relaxed)) {
                regs.xmm1.f32[0] = short_fade;
            }
        }
    };

    bool              g_wait_patched = false;
    char              g_wait_error[256] {};
    bool              g_configured   = false;
    bool              g_logo_patched = false;
    char              g_logo_error[256] {};
    char              g_disclaimer_error[256] {};
    mem::MidHook      g_disclaimer_hook;
    std::atomic<bool> g_disclaimer_suppressed {false};

    struct SkipDisclaimerResource {
        static constexpr std::string_view name = "IntroSkipDisclaimer";

        void operator()(mem::Registers &regs) const {
            if (regs.r12 == 0 || g_disclaimer_suppressed.load(std::memory_order_relaxed)) {
                return;
            }
            const auto *path = *reinterpret_cast<const char *const *>(regs.r12 - 8);
            if (path != nullptr &&
                std::strcmp(path, "UI\\fire\\bin\\SavegameDisclaimer.feu") == 0 &&
                !g_disclaimer_suppressed.exchange(true, std::memory_order_relaxed)) {
                regs.rax = 0;
            }
        }
    };
} // namespace

namespace early {
    void install_intro_skip() {
        if (g_configured) {
            return;
        }
        g_configured = true;

        // Scan before changing either site. No callbacks need the logger or
        // registry, which are initialized later on the worker thread.
        const bool vmpless = game::is_vmpless();
        const auto logo = patterns::find_unique("INTRO_LOGO_BRANCH", vmpless ?
            "0F B6 C0 85 C0 75 1A E8 ? ? ? ? 48 8B D0 48 8B 8C 24 90 01 00 00 E8 ? ? ? ? E9 ? ? ? ? 48 8D 05" : logo_pattern,
            vmpless ? 3 : 0);
        const auto disclaimer = patterns::find_unique("DISCLAIMER_RESOURCE", disclaimer_pattern, 4);
        const auto wait = patterns::find_unique("DISCLAIMER_WAIT", vmpless ?
            "FF 50 40 0F B6 C0 85 C0 0F 84 ? ? ? ? 48 8B 44 24 70 0F 57 C0 0F 2F 40 68" : disclaimer_wait_pattern,
            vmpless ? 14 : 0x12);
        const auto disclaimer_fade =
            patterns::find_unique("DISCLAIMER_FADE", vmpless ?
                "B2 01 48 8B 0D ? ? ? ? E8 ? ? ? ? F3 0F 10 0D ? ? ? ? 48 8B 0D ? ? ? ? E8 ? ? ? ? 48 8B 05" : disclaimer_fade_pattern,
                vmpless ? 29 : 0x36);
        const auto start_fade =
            patterns::find_unique("START_SCREEN_FADE", vmpless ?
                "33 D2 48 8B 4C 24 20 E8 ? ? ? ? F3 0F 10 0D ? ? ? ? 48 8B 4C 24 20 E8 ? ? ? ? 48 8B 4C 24 20 E8" : start_fade_pattern,
                vmpless ? 25 : 0x15);
        const auto previous_name = diagnostics::current_hook_name();
        diagnostics::set_current_hook_name("IntroSkip");
        if (logo) {
            // test al, al -> test al, 0: set ZF without changing AL so the
            // game's existing branch bypasses the logo (Lyall's patch).
            constexpr std::uint8_t patch[] {0xA8, 0x00};
            const auto             method = mem::protect_method();
            mem::set_protect_method(mem::ProtectMethod::nt_protect);
            g_logo_patched = mem::write(*logo, patch, sizeof(patch));
            mem::set_protect_method(method);
            if (!g_logo_patched) {
                strcpy_s(g_logo_error, "could not write the logo branch patch");
            }
        } else {
            strncpy_s(g_logo_error, logo.error().c_str(), _TRUNCATE);
        }
        if (disclaimer) {
            auto hook = mem::make_hook<SkipDisclaimerResource>(*disclaimer);
            if (hook) {
                g_disclaimer_hook = std::move(*hook);
            } else {
                strncpy_s(g_disclaimer_error, hook.error().c_str(), _TRUNCATE);
            }
        } else {
            strncpy_s(g_disclaimer_error, disclaimer.error().c_str(), _TRUNCATE);
        }
        if (wait) {
            // The FEU hook hides the disclaimer artwork, but its operation
            // still displays the generic loading screen and waits three seconds.
            // Keep the original readiness check, then use its success path.
            // Do not change any loading-screen manager or fade durations.
            const auto distance = vmpless ? 0xB7 : 0x76;
            const auto *complete = reinterpret_cast<const std::uint8_t *>(*wait + distance);
            constexpr std::uint8_t retail_args[] {0x48, 0x8B, 0xCB, 0x48, 0x8B, 0xD0, 0xE8};
            constexpr std::uint8_t vmpless_args[] {0x48, 0x8B, 0xD0, 0x48, 0x8B, 0x4C, 0x24, 0x70, 0xE8};
            if (complete[0] == 0xE8 &&
                std::memcmp(complete + 5, vmpless ? vmpless_args : retail_args,
                            vmpless ? sizeof(vmpless_args) : sizeof(retail_args)) == 0) {
                const std::uint8_t jump[] {0xE9, static_cast<std::uint8_t>(distance - 5), 0, 0, 0};
                const auto             method = mem::protect_method();
                mem::set_protect_method(mem::ProtectMethod::nt_protect);
                g_wait_patched = mem::write(*wait, jump, sizeof(jump));
                mem::set_protect_method(method);
                if (!g_wait_patched) {
                    strcpy_s(g_wait_error, "could not bypass the disclaimer wait");
                }
            } else {
                strcpy_s(g_wait_error, "unexpected disclaimer completion code");
            }
        } else {
            strncpy_s(g_wait_error, wait.error().c_str(), _TRUNCATE);
        }
        if (disclaimer_fade) {
            auto hook = mem::make_hook<ShortenDisclaimerFade>(*disclaimer_fade);
            if (hook) {
                g_disclaimer_fade_hook = std::move(*hook);
            } else {
                strncpy_s(g_disclaimer_fade_error, hook.error().c_str(), _TRUNCATE);
            }
        } else {
            strncpy_s(g_disclaimer_fade_error, disclaimer_fade.error().c_str(), _TRUNCATE);
        }
        if (start_fade && g_disclaimer_fade_hook) {
            auto hook = mem::make_hook<ShortenStartFade>(*start_fade);
            if (hook) {
                g_start_fade_hook = std::move(*hook);
            } else {
                strncpy_s(g_start_fade_error, hook.error().c_str(), _TRUNCATE);
            }
        } else {
            strncpy_s(g_start_fade_error,
                      start_fade ? "disclaimer fade hook unavailable" : start_fade.error().c_str(),
                      _TRUNCATE);
        }
        diagnostics::set_current_hook_name(previous_name);
    }
} // namespace early

namespace hooks {
    auto HookTraits<game::IntroSkipHook>::install(const Addrs & /*addrs*/) -> bool {
        if (!g_configured) {
            log::get()->warn("IntroSkip: not enabled at plugin load; restart to enable");
            return false;
        }
        if (!g_logo_patched) {
            log::get()->error("IntroSkip: logo patch failed: {}", g_logo_error);
        }
        if (!g_disclaimer_hook) {
            log::get()->error("IntroSkip: disclaimer hook failed: {}", g_disclaimer_error);
        }
        if (!g_wait_patched) {
            log::get()->error("IntroSkip: disclaimer wait patch failed: {}", g_wait_error);
        }
        if (!g_disclaimer_fade_hook) {
            log::get()->error("IntroSkip: disclaimer fade hook failed: {}",
                              g_disclaimer_fade_error);
        }
        if (!g_start_fade_hook) {
            log::get()->error("IntroSkip: start-screen fade hook failed: {}", g_start_fade_error);
        }
        log::get()->info("IntroSkip: disclaimer fade {}, start-screen fade {}",
                         g_disclaimer_fade_hook ? "shortened" : "unchanged",
                         g_start_fade_hook ? "shortened" : "unchanged");
        log::get()->info(
            "IntroSkip: early logo patch {}, early disclaimer hook {}, disclaimer wait bypass {}",
            g_logo_patched ? "installed" : "unavailable",
            g_disclaimer_hook ? "installed" : "unavailable",
            g_wait_patched ? "installed" : "unavailable");
        return g_logo_patched || static_cast<bool>(g_disclaimer_hook) || g_wait_patched ||
               static_cast<bool>(g_disclaimer_fade_hook);
    }
} // namespace hooks
