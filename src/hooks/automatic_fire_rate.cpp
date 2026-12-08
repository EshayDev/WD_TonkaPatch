#include "hooks/automatic_fire_rate.hpp"

#include <cmath>
#include <cstring>

#include <algorithm>
#include <atomic>
#include <chrono>

#include "logger.hpp"

#include "hooks/hooks.hpp"
#include "mem/hook.hpp"

namespace hooks {
    namespace {
        using Tag   = game::AutomaticFireRateHook;
        using Clock = std::chrono::steady_clock;
        mem::MidHook      g_gate, g_completed;
        std::uintptr_t    g_held_return, g_not_ready;
        std::atomic<bool> g_ready {false};

        template<typename T>
        auto read(std::uintptr_t address) -> T {
            T value;
            std::memcpy(&value, reinterpret_cast<const void *>(address), sizeof value);
            return value;
        }

        struct Burst {
            std::uintptr_t    weapon {};
            float             elapsed {}, delta {}, phase {}, target {};
            bool              completed {};
            Clock::time_point timestamp {};
        };
        thread_local Burst burst;

        auto held_automatic(const mem::Registers &r, std::uintptr_t weapon) -> bool {
            const auto caller_slot = game::is_vmpless() ? r.rsp + 0x4b8 : r.rbp + 0x108;
            if (read<std::uintptr_t>(caller_slot) != g_held_return)
                return false;
            const auto descriptor = read<std::uintptr_t>(weapon + 0x490);
            return descriptor && read<unsigned>(descriptor + 0x3c) == 1;
        }

        struct FireGate {
            static constexpr auto name = "AutomaticFireRate";
            void                  operator()(mem::Registers &r) const {
                if (!g_ready.load(std::memory_order_acquire))
                    return;
                if (!registry().enabled<Tag>()) {
                    burst = {};
                    return;
                }
                const auto weapon = game::is_vmpless() ? r.rax : r.rbx;
                if (!held_automatic(r, weapon))
                    return;
                const auto  now        = Clock::now();
                const bool  continuous = burst.weapon == weapon &&
                                         now - burst.timestamp < std::chrono::milliseconds(100);
                const float elapsed    = read<float>(weapon + 0x34);
                const float interval   = game::is_vmpless() ? read<float>(r.rsp + 0x5c)
                                                            : r.xmm10.f32[0];
                const float delta = continuous ? elapsed - (burst.completed ? 0.f : burst.elapsed)
                                               : 0.f;
                // The native timer resets to zero after firing. Reproduce its 30 Hz
                // rounding, carrying sub-frame error so jitter doesn't delay every shot.
                const float target = std::ceil(interval * 30.f - 1e-5f) / 30.f;
                const float phase  = continuous && burst.target == target ? burst.phase : 0.f;
                burst              = {weapon, elapsed, delta, phase, target, false, now};
                if (delta > 0 && delta < 1.f / 31 && interval > 0 && interval < 2 &&
                    elapsed >= interval && elapsed + phase + delta * 0.5f < target) {
                    r.rip = g_not_ready;
                }
            }
        };

        struct ShotCompleted {
            static constexpr auto name = "AutomaticFireRate";
            void                  operator()(mem::Registers &r) const {
                const auto weapon = game::is_vmpless() ? r.rax : r.rbx;
                if (!g_ready.load(std::memory_order_acquire) || burst.weapon != weapon ||
                    !registry().enabled<Tag>() || !held_automatic(r, weapon))
                    return;
                burst.completed = true;
                const float dt  = burst.delta;
                burst.phase = dt > 0 && dt < 1.f / 31 && burst.elapsed < burst.target + 2 * dt
                                  ? std::clamp(burst.phase + burst.elapsed - burst.target, -dt, dt)
                                  : 0.f;
            }
        };
    } // namespace

    auto HookTraits<Tag>::install(const Addrs &a) -> bool {
        const auto gate  = *a.fire_interval_gate;
        g_held_return    = *a.held_fire_call + 5;
        const auto entry = g_held_return + read<std::int32_t>(g_held_return - 4);
        // Verify the native frame layout before using its saved return address.
        const bool  vmpless = game::is_vmpless();
        const char *frame   = vmpless ? "\x48\x89\x4c\x24\x08\x48\x81\xec\xb8\x04\x00\x00"
                                      : "\x55\x53\x57\x41\x56\x48\x8d\xac\x24\x18\xff\xff\xff";
        if (gate - entry != (vmpless ? 0x7bu : 0x5cu) ||
            std::memcmp(reinterpret_cast<const void *>(entry + 0xf), frame, vmpless ? 12 : 13) !=
                0) {
            log::get()->warn("AutomaticFireRate: unrecognized firing routine");
            return false;
        }
        g_not_ready    = vmpless ? gate + 7 + read<std::int8_t>(gate + 6)
                                 : gate + 11 + read<std::int32_t>(gate + 7);
        auto completed = mem::make_hook<ShotCompleted>(*a.shot_completed);
        if (!completed) {
            log::get()->error("AutomaticFireRate: {}", completed.error());
            return false;
        }
        auto interval = mem::make_hook<FireGate>(gate);
        if (!interval) {
            log::get()->error("AutomaticFireRate: {}", interval.error());
            return false;
        }
        g_completed = std::move(*completed);
        g_gate      = std::move(*interval);
        g_ready.store(true, std::memory_order_release);
        return true;
    }
} // namespace hooks
