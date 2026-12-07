// Sprint strafe: steering while sprinting pushes the character sideways by a
// fixed distance every frame, so the slide grows with framerate (about 1.5 m/s
// at 30 FPS, over 10 m/s at 200+ FPS). Scale that per-frame distance by the
// frame time so it matches 30 FPS at any framerate.
#include "hooks/sprint_strafe.hpp"

#include <cmath>

#include <atomic>

#include "logger.hpp"

#include "hooks/hooks.hpp"
#include "mem/hook.hpp"

namespace hooks {
    namespace {
        using Tag = game::SprintStrafeHook;

        constexpr float kReferenceRate = 30.0f;

        mem::MidHook      g_entry_hook;
        mem::MidHook      g_offset_hook;
        std::atomic<bool> g_ready {false};
        // Locomotion updates run on job threads; each keeps its own frame time.
        thread_local float g_frame_dt = 0.0f;

        // Locomotion update entry (sub_7FFBFEF099C0(this, dt)): dt is in xmm1.
        struct RecordFrameTime {
            static constexpr std::string_view name = "SprintStrafe";

            void operator()(mem::Registers &regs) const { g_frame_dt = regs.xmm1.f32[0]; }
        };

        // Just before the sprint side push is halved and added to the mover's
        // extra displacement (+9Ch..+A4h): x in xmm7, y in xmm9, z in xmm6.
        // The push is clamped to 0.1 m per frame with no frame time, which is
        // its 30 FPS tuning; scale it by dt * 30.
        struct ScaleSideOffset {
            static constexpr std::string_view name = "SprintStrafe";

            void operator()(mem::Registers &regs) const {
                if (!g_ready.load(std::memory_order_acquire) || !registry().enabled<Tag>()) {
                    return;
                }
                const float dt = g_frame_dt;
                if (!(dt > 0.0f) || !std::isfinite(dt)) {
                    return;
                }
                // Cap the scale so a hitch never pushes more than four 30 FPS frames.
                const float scale = std::fmin(dt * kReferenceRate, 4.0f);
                if (game::is_vmpless()) {
                    // This build passes the vector and its scalar to a helper.
                    regs.xmm1.f32[0] *= scale;
                    return;
                }
                regs.xmm7.f32[0] *= scale;
                regs.xmm9.f32[0] *= scale;
                regs.xmm6.f32[0] *= scale;
            }
        };
    } // namespace

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        auto entry = mem::make_hook<RecordFrameTime>(*addrs.locomotion_update);
        if (!entry) {
            log::get()->error("SprintStrafe: {}", entry.error());
            return false;
        }
        auto offset = mem::make_hook<ScaleSideOffset>(*addrs.sprint_side_offset);
        if (!offset) {
            log::get()->error("SprintStrafe: {}", offset.error());
            return false;
        }
        g_entry_hook  = std::move(*entry);
        g_offset_hook = std::move(*offset);
        g_ready.store(true, std::memory_order_release);
        log::get()->info("SprintStrafe: sprint side push scaled to frame time (live toggle)");
        return true;
    }
} // namespace hooks
