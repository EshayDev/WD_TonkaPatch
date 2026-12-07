// Vehicle-speed limit adjustment identified in Living_City by The Silver.
#include "hooks/driving_profiler.hpp"

#include <cmath>
#include <cstring>

#include <atomic>
#include <utility>

#include "logger.hpp"

#include "mem/hook.hpp"

namespace hooks {
    namespace {
        mem::MidHook      g_settings_hook;
        std::atomic<bool> g_reported {false};

        struct AdjustProfilerSpeedLimit {
            static constexpr std::string_view name = "DrivingProfiler";

            void operator()(mem::Registers &regs) const {
                // CPDAProfilerApplication initialization, after the validated
                // SProfilerGlobalSettings pointer is stored at application+0xD8.
                // RBX is the loaded settings resource, not the application.
                const auto settings = game::is_vmpless() ? regs.rax : regs.rbx;
                if (settings == 0) {
                    return;
                }
                auto *field = reinterpret_cast<void *>(settings + 0x20);
                float original;
                std::memcpy(&original, field, sizeof(original));
                if (!std::isfinite(original) || original < 0.0f) {
                    return;
                }
                // Match LC's 15 -> 500 field edit without lowering a larger
                // data-mod limit. fMaxPlayerSpeedOnFoot at +0x24 is untouched,
                // as are all mission/context restrictions and portrait data.
                constexpr float limit    = 500.0f;
                const float     adjusted = original < limit ? limit : original;
                std::memcpy(field, &adjusted, sizeof(adjusted));
                if (!g_reported.exchange(true, std::memory_order_relaxed)) {
                    log::get()->info(
                        "DrivingProfiler: fMaxPlayerSpeed {} -> {} (on-foot limit unchanged)",
                        original,
                        adjusted);
                }
            }
        };
    } // namespace

    auto HookTraits<game::DrivingProfilerHook>::install(const Addrs &addrs) -> bool {
        auto hook = mem::make_hook<AdjustProfilerSpeedLimit>(*addrs.profiler_settings_loaded);
        if (!hook) {
            log::get()->error("DrivingProfiler: {}", hook.error());
            return false;
        }
        g_settings_hook = std::move(*hook);
        log::get()->info("DrivingProfiler: settings hook installed (restart to change)");
        return true;
    }
} // namespace hooks
