// Rain is tuned for 30 FPS. Streaks are drawn with the frame time as their exposure,
// so short frames give short, bright streaks that blend toward the droplets meant for
// slow motion. Splashes last four rendered frames, and aren't drawn at all above 100 FPS.
// Ripples on wet surfaces are simulated once per frame.
// Step them all at 30 Hz. In between, splashes hold still in the world, and streaks follow the
// camera's movement. Held still, close streaks would fly past while sprinting.
#include "hooks/rain_streaks.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <algorithm>
#include <array>
#include <chrono>
#include <mutex>
#include <unordered_map>
#include <utility>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp"

#include "hooks/hooks.hpp"
#include "mem/hook.hpp"

namespace hooks {
    namespace {
        using Tag   = game::RainHook;
        using Clock = std::chrono::steady_clock;

        constexpr float kReferenceRate = 30.0f;
        // Frames longer than this always step, so a jittery 30 FPS cap stays native.
        constexpr float kNativeFrame = 1.0f / 32.0f;

        template<typename T>
        auto field(void *object, std::size_t offset) -> T & {
            return *reinterpret_cast<T *>(static_cast<std::uint8_t *>(object) + offset);
        }

        class Ticker {
            Clock::time_point last_ {};
            float             phase_ = 0.0f;

          public:
            // Call once per frame.
            auto step() -> bool {
                const auto  now     = Clock::now();
                const float elapsed = std::chrono::duration<float>(now - last_).count();
                last_               = now;
                if (elapsed >= kNativeFrame) {
                    phase_ = 0.0f;
                    return true;
                }
                phase_ += elapsed * kReferenceRate;
                if (phase_ < 1.0f) {
                    return false;
                }
                phase_ = std::min(phase_ - 1.0f, 1.0f);
                return true;
            }
        };

        using Vec3 = std::array<float, 3>;

        auto distance(const Vec3 &a, const Vec3 &b) -> float {
            return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
        }

        // One layer of GPU rain, from near to far.
        struct Layer {
            Ticker ticker;
            float  pending  = 0.0f; // time not simulated yet
            float  exposure = 0.0f; // time simulated by the last step
            bool   swapped  = false;
            bool   moved    = true; // anchor is out of date
            Vec3   anchor {};       // camera position at the last step
        };

        using FrameTime = float (*)(void *, float, bool);
        safetyhook::InlineHook g_frame_time_hook;
        FrameTime              g_original_frame_time = nullptr;
        mem::MidHook           g_draw_hook, g_splash_hook, g_splash_gate_hook, g_ripple_hook;
        std::mutex             g_mutex;
        std::unordered_map<void *, Layer> g_layers;

        // A frame without a step draws the last target, which is one step behind.
        void swap_positions(void *rain, Layer &layer) {
            std::swap(field<void *>(rain, 0x98), field<void *>(rain, 0xA0));
            layer.swapped = !layer.swapped;
        }

        // Asked twice per layer and frame: to decide whether to simulate, then, if
        // the layer is visible, by the draw after it has picked its textures.
        auto detour_frame_time(void *rain, float scale_power, bool drawing) -> float {
            const std::scoped_lock lock(g_mutex);
            auto                  &layer = g_layers[rain];
            if (layer.swapped) {
                swap_positions(rain, layer);
            }
            // Both users multiply the frame time by this. The engine resets it to 1.
            auto       &scale = field<float>(rain, 0x68);
            const float frame = g_original_frame_time(rain, scale_power, drawing);
            if (drawing) {
                scale = 1.0f;
                return registry().enabled<Tag>() && layer.exposure > 0.0f ? layer.exposure : frame;
            }
            if (!registry().enabled<Tag>()) {
                layer.pending = layer.exposure = 0.0f;
                return frame;
            }
            const bool resetting = field<unsigned>(rain, 0x34) != 0;
            const bool running   = frame > 0.000001f; // the engine's own pause test
            const bool step      = layer.ticker.step() || resetting;
            if (step || !running) {
                layer.moved = true;
            }
            if (running) {
                layer.pending += frame;
                if (step) {
                    scale          = layer.pending / frame;
                    layer.exposure = layer.pending;
                    layer.pending  = 0.0f;
                    return frame;
                }
            }
            swap_positions(rain, layer);
            return 0.0f;
        }

        // The camera's shader constants. The matrices are rows to dot with a column vector.
        struct Viewport {
            std::uint32_t                           type;
            void                                   *buffer;
            std::uint64_t                           dirty;
            std::uint32_t                           buffer_frame;
            bool                                    one_frame;
            std::array<std::uint8_t, 0x13>          pad1;
            std::array<std::array<float, 4>, 4>     view_projection; // 30h
            std::array<std::uint8_t, 0xD0 - 0x70>   pad2;
            std::array<std::array<float, 4>, 3>     view; // D0h
            std::array<std::uint8_t, 0x2D0 - 0x100> pad3;
            Vec3                                    position; // 2D0h
            std::array<std::uint8_t, 0x310 - 0x2DC> pad4;
            Vec3                                    direction; // 310h
            std::array<std::uint8_t, 0x890 - 0x31C> rest;
        };
        static_assert(offsetof(Viewport, one_frame) == 0x1C);
        static_assert(offsetof(Viewport, view_projection) == 0x30);
        static_assert(offsetof(Viewport, view) == 0xD0);
        static_assert(offsetof(Viewport, position) == 0x2D0);
        static_assert(offsetof(Viewport, direction) == 0x310);
        static_assert(sizeof(Viewport) == 0x890);

        // Draw with the camera position of the last step, then shift the result by the
        // camera's movement since. An item's constants replace those of its job.
        struct FollowCamera {
            static constexpr std::string_view name = "RainStreaks";

            void operator()(mem::Registers &regs) const {
                // Enough for several frames. The render thread reads them later.
                alignas(16) static std::array<Viewport, 64> copies {};
                static std::size_t                          next   = 0;
                static bool                                 warned = false;

                if (!registry().enabled<Tag>()) {
                    return;
                }
                auto *item   = reinterpret_cast<void *>(regs.rax);
                auto *camera = field<void *>(reinterpret_cast<void *>(regs.r12), 0x30);
                auto *job    = field<void *>(reinterpret_cast<void *>(regs.rbp), 0xA8);
                auto &count  = field<unsigned>(item, 0xC8);
                if (camera == nullptr || job == nullptr || count >= 12) {
                    return;
                }
                const auto      position  = field<Vec3>(camera, 0x1E0);
                const auto      direction = field<Vec3>(camera, 0x1EC);
                const Viewport *source    = nullptr;
                for (const std::size_t slot : {0xF8, 0x100, 0x108}) {
                    const auto *constants = field<const Viewport *>(job, slot);
                    if (constants != nullptr && distance(constants->position, position) < 0.01f &&
                        distance(constants->direction, direction) < 0.01f) {
                        source = constants;
                        break;
                    }
                }
                if (source == nullptr) {
                    if (!std::exchange(warned, true)) {
                        log::get()->warn("RainStreaks: no camera constants; streaks won't follow");
                    }
                    return;
                }

                const std::scoped_lock lock(g_mutex);
                auto                  &layer = g_layers[reinterpret_cast<void *>(regs.rdi)];
                // Also catches cuts and teleports.
                if (layer.moved || distance(position, layer.anchor) > 4.0f) {
                    layer.moved  = false;
                    layer.anchor = position;
                }
                // Replace the constants even when the camera hasn't moved, or this layer
                // would inherit the previous layer's.
                auto &copy = copies[next++ % copies.size()];
                std::memcpy(&copy, source, sizeof(copy));
                copy.buffer       = nullptr;
                copy.dirty        = ~0ull;
                copy.buffer_frame = 0;
                copy.one_frame    = true;
                copy.position     = layer.anchor;
                const auto shift  = [&](auto &rows) {
                    for (auto &row : rows) {
                        for (std::size_t i = 0; i < 3; ++i) {
                            row[3] += row[i] * (position[i] - layer.anchor[i]);
                        }
                    }
                };
                shift(copy.view_projection);
                shift(copy.view);
                field<Viewport *>(item, 0x28 + sizeof(void *) * count++) = &copy;
            }
        };

        // One group of splashes: its animation frame, vertices, world position, and
        // which sixteenth of the vertices it shows.
        struct SplashGroup {
            int                  frame;
            void                *vertices;
            std::array<float, 3> position;
            int                  window;
        };
        static_assert(sizeof(SplashGroup) == 32);

        // Every frame, all groups advance one animation frame and the oldest one
        // moves to the camera with new splashes. Runs after that, before drawing.
        struct HoldSplashes {
            static constexpr std::string_view name = "RainStreaks";

            void operator()(mem::Registers &regs) const {
                constexpr unsigned                      kGroups = 4;
                static Ticker                           ticker;
                static void                            *owner = nullptr;
                static std::array<SplashGroup, kGroups> held {};

                auto      *splashes = reinterpret_cast<void *>(regs.rdi);
                auto      *groups   = field<SplashGroup *>(splashes, 0x18);
                const auto count    = field<unsigned>(splashes, 0x20);
                if (!registry().enabled<Tag>() || groups == nullptr || count != kGroups) {
                    return;
                }
                const std::scoped_lock lock(g_mutex);
                if (ticker.step() || owner != splashes) {
                    owner = splashes;
                    std::copy_n(groups, kGroups, held.begin());
                    return;
                }
                std::copy_n(held.begin(), kGroups, groups);
                // The oldest group, which the engine advances after drawing.
                auto &oldest = field<unsigned>(splashes, 0x2C);
                oldest       = (oldest + kGroups - 1) % kGroups;
            }
        };

        // Splashes are skipped when the frame is shorter than 10 ms, meant for slow
        // motion. The draw also fades them by time scale, so only pausing needs it.
        struct AllowSplashes {
            static constexpr std::string_view name = "RainStreaks";

            void operator()(mem::Registers &regs) const {
                if (regs.xmm0.f32[0] > 0.0f && registry().enabled<Tag>()) {
                    regs.xmm0.f32[0] = 1.0f;
                }
            }
        };

        // With animated ripples off, the engine adds frames to a timer (+598h) and
        // updates when it reaches ten seconds. Use that path to skip a frame and to
        // collect the skipped time.
        struct HoldRipples {
            static constexpr std::string_view name = "RainStreaks";

            void operator()(mem::Registers &regs) const {
                static Ticker ticker;

                constexpr std::uintptr_t kAnimated = 0xFF; // the low byte
                static const bool        asia      = game::is_asia_106329();
                auto                    &flags     = asia ? regs.r13 : regs.rdi;
                if ((flags & kAnimated) == 0 || !registry().enabled<Tag>()) {
                    return;
                }
                const std::scoped_lock lock(g_mutex);
                auto &skipped = field<float>(reinterpret_cast<void *>(regs.rbx), 0x598);
                if (ticker.step()) {
                    regs.xmm0.f32[0] += skipped;
                    skipped = 0.0f;
                } else {
                    flags &= ~kAnimated;
                }
            }
        };
    } // namespace

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        auto hook = safetyhook::InlineHook::create(reinterpret_cast<void *>(*addrs.rain_frame_time),
                                                   reinterpret_cast<void *>(&detour_frame_time),
                                                   safetyhook::InlineHook::StartDisabled);
        if (!hook) {
            log::get()->error("RainStreaks: could not hook the rain frame time");
            return false;
        }
        g_frame_time_hook     = std::move(*hook);
        g_original_frame_time = g_frame_time_hook.original<FrameTime>();
        if (!g_frame_time_hook.enable()) {
            g_frame_time_hook = {};
            log::get()->error("RainStreaks: could not enable the rain frame time hook");
            return false;
        }
        if (addrs.rain_draw_constants) {
            if (auto draw = mem::make_hook<FollowCamera>(*addrs.rain_draw_constants)) {
                g_draw_hook = std::move(*draw);
            } else {
                log::get()->error("RainStreaks: {}", draw.error());
            }
        }
        if (addrs.rain_splashes_advanced && addrs.rain_splash_gate) {
            auto splashes = mem::make_hook<HoldSplashes>(*addrs.rain_splashes_advanced);
            auto gate     = mem::make_hook<AllowSplashes>(*addrs.rain_splash_gate);
            if (splashes && gate) {
                g_splash_hook      = std::move(*splashes);
                g_splash_gate_hook = std::move(*gate);
            } else {
                log::get()->error("RainStreaks: could not hook the rain splashes");
            }
        }
        if (addrs.rain_ripple_time) {
            if (auto ripples = mem::make_hook<HoldRipples>(*addrs.rain_ripple_time)) {
                g_ripple_hook = std::move(*ripples);
            } else {
                log::get()->error("RainStreaks: {}", ripples.error());
            }
        }
        log::get()->info("RainStreaks: rain, splashes and ripples stepped at 30 Hz (live toggle)");
        return true;
    }
} // namespace hooks
