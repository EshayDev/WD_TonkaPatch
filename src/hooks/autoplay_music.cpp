// The audio options page edits its own copy of the settings and writes all of
// them back on the way out. Opening it copies the four volumes from the profile
// but not "autoplay songs in vehicles", whose copy starts out on, so leaving the
// page turns autoplay on unless that option was changed. Copy it as well.
#include "hooks/autoplay_music.hpp"

#include <cstdint>

#include <utility>

#include "logger.hpp"

#include "hooks/hooks.hpp"
#include "mem/hook.hpp"

namespace hooks {
    namespace {
        using Tag = game::AutoplayMusicHook;

        mem::MidHook g_hook;

        // Audio page load (sub_7FFBFE242700), before it copies the volumes:
        // sound profile +11h -> page +D8h. VMPLESS keeps both on the stack.
        struct LoadAutoplay {
            static constexpr std::string_view name = "AutoplayMusic";

            void operator()(mem::Registers &regs) const {
                if (!registry().enabled<Tag>()) {
                    return;
                }
                auto profile = regs.rcx;
                auto page    = regs.rbx;
                if (game::is_vmpless()) {
                    profile = *reinterpret_cast<const std::uintptr_t *>(regs.rsp + 0x20);
                    page    = *reinterpret_cast<const std::uintptr_t *>(regs.rsp + 0x60);
                }
                *reinterpret_cast<std::uint8_t *>(page + 0xD8) =
                    *reinterpret_cast<const std::uint8_t *>(profile + 0x11);
            }
        };
    } // namespace

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        auto hook = mem::make_hook<LoadAutoplay>(*addrs.audio_options_load);
        if (!hook) {
            log::get()->error("AutoplayMusic: {}", hook.error());
            return false;
        }
        g_hook = std::move(*hook);
        log::get()->info("AutoplayMusic: audio options keep the autoplay setting (live toggle)");
        return true;
    }
} // namespace hooks
