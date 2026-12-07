// Adapted from WatchDogsFix by Lyall (MIT, copyright 2025 Lyall).
// https://codeberg.org/Lyall/WatchDogsFix
#include "hooks/ultrawide.hpp"

#include <cstdint>

#include <array>
#include <atomic>
#include <utility>

#include "logger.hpp"

#include "hooks/hooks.hpp"
#include "hooks/ultrawide_math.hpp"
#include "mem/hook.hpp"

namespace hooks {
    namespace {
        using Tag = game::UltrawideHook;

        std::array<mem::MidHook, 8> g_hooks;
        std::atomic<bool>           g_ready {false};
        // Pack both dimensions so readers never see half of a mode change.
        std::atomic<std::uint64_t> g_resolution {0};

        auto multiplier() -> float {
            if (!g_ready.load(std::memory_order_acquire) || !registry().enabled<Tag>()) {
                return 1.0f;
            }
            const auto size = g_resolution.load(std::memory_order_relaxed);
            return ultrawide::aspect_multiplier(static_cast<int>(size >> 32),
                                                static_cast<int>(size & 0xFFFFFFFFU));
        }

        struct ActiveResolution {
            static constexpr std::string_view name = "UltrawideResolution";

            void operator()(mem::Registers &regs) const {
                // Engine display setup, before width/height are stored at +24/+28.
                // This observes the mode the game accepted, including XML modes.
                const auto width  = static_cast<std::int32_t>(regs.r15);
                const auto height = static_cast<std::int32_t>(regs.r14);
                if (width <= 0 || height <= 0) {
                    return;
                }
                const auto size = (static_cast<std::uint64_t>(width) << 32) |
                                  static_cast<std::uint32_t>(height);
                if (g_resolution.exchange(size, std::memory_order_relaxed) != size) {
                    log::get()->info("Ultrawide: active resolution {}x{} (aspect {:.4f})",
                                     width,
                                     height,
                                     static_cast<float>(width) / static_cast<float>(height));
                }
            }
        };

        struct CameraFov {
            static constexpr std::string_view name = "UltrawideCamera";

            void operator()(mem::Registers &regs) const {
                // Gameplay camera FOV in degrees, before conversion to radians.
                // DLAA adds jitter later, after the scene projection is built.
                auto &degrees = game::is_vmpless() ? regs.xmm0.f32[0] : regs.xmm6.f32[0];
                degrees = ultrawide::widen_degrees(degrees, multiplier());
            }
        };

        struct PhoneFov {
            static constexpr std::string_view name = "UltrawidePhone";

            void operator()(mem::Registers &regs) const {
                const float scale = multiplier();
                if (scale > 1.0f && regs.rax != 0) {
                    const float radians = *reinterpret_cast<const float *>(regs.rax + 0x2C);
                    if (ultrawide::valid_fov(radians)) {
                        regs.xmm3.f32[0] = 1.0f / ultrawide::restore_radians(radians, scale);
                    }
                }
            }
        };

        struct InteractionFov {
            static constexpr std::string_view name = "UltrawideInteraction";

            void operator()(mem::Registers &regs) const {
                auto &radians = game::is_vmpless() ? regs.xmm0.f32[0] : regs.xmm6.f32[0];
                radians = ultrawide::restore_radians(radians, multiplier());
            }
        };

        struct WeaponWheelPosition {
            static constexpr std::string_view name = "UltrawideWeaponPosition";

            void operator()(mem::Registers &regs) const {
                const float scale = multiplier();
                if (scale > 1.0f) {
                    regs.xmm0.f32[0] /= scale;
                }
            }
        };

        struct WeaponWheelFov {
            static constexpr std::string_view name = "UltrawideWeaponFov";

            void operator()(mem::Registers &regs) const {
                regs.xmm0.f32[0] = ultrawide::restore_radians(regs.xmm0.f32[0], multiplier());
            }
        };

        struct MinimapIconScale {
            static constexpr std::string_view name = "UltrawideMinimapIcons";

            void operator()(mem::Registers &regs) const {
                // After both uses of the shared 1/900 constant: xmm9 holds
                // the X scale; xmm0 is about to multiply the Y scale. Match
                // Lyall's correction on both axes without editing the constant.
                const float scale = multiplier();
                if (scale > 1.0f) {
                    if (game::is_vmpless()) {
                        // Both axes divide by the local copy of 900 in this build.
                        regs.xmm0.f32[0] *= scale;
                    } else {
                        regs.xmm9.f32[0] /= scale;
                        regs.xmm0.f32[0] /= scale;
                    }
                }
            }
        };

        struct MinimapPosition {
            static constexpr std::string_view name = "UltrawideMinimapPosition";

            void operator()(mem::Registers &regs) const {
                const auto ui = game::is_vmpless()
                    ? *reinterpret_cast<const std::uintptr_t *>(regs.rsp + 0x110) : regs.rbx;
                if (ui == 0 || !g_ready.load(std::memory_order_acquire)) {
                    return;
                }
                // The HUD updates on its UI thread. Remember an adjusted
                // instance so returning to 16:9 (or disabling) restores it.
                static thread_local std::uintptr_t adjusted = 0;
                const float                        scale    = multiplier();
                if (scale <= 1.0f && adjusted != ui) {
                    return;
                }
                auto       *position = reinterpret_cast<float *>(ui + 0xAC);
                const float desired  = 0.5f + (0.84f - 0.5f) / scale;
                if (*position != desired) {
                    *position = desired;
                    // Take JNZ into the minimap refresh even if size is unchanged.
                    regs.rflags &= ~(std::uintptr_t {1} << 6);
                }
                adjusted = scale > 1.0f ? ui : 0;
            }
        };

        template<typename Functor>
        auto arm(mem::MidHook &slot, std::uintptr_t address) -> bool {
            auto hook = mem::make_hook<Functor>(address);
            if (!hook) {
                log::get()->error("Ultrawide: {}: {}", Functor::name, hook.error());
                return false;
            }
            slot = std::move(*hook);
            return true;
        }
    } // namespace

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        // No correction becomes active until every companion hook is armed.
        // Local ownership rolls everything back if any installation fails.
        std::array<mem::MidHook, 8> hooks;
        if (!arm<ActiveResolution>(hooks[0], *addrs.active_resolution) ||
            !arm<CameraFov>(hooks[1], *addrs.camera_fov) ||
            !arm<PhoneFov>(hooks[2], *addrs.phone_fov) ||
            !arm<InteractionFov>(hooks[3], *addrs.interaction_fov) ||
            !arm<WeaponWheelPosition>(hooks[4], *addrs.weapon_wheel_position) ||
            !arm<WeaponWheelFov>(hooks[5], *addrs.weapon_wheel_fov) ||
            !arm<MinimapIconScale>(hooks[6], *addrs.minimap_icon_scale) ||
            !arm<MinimapPosition>(hooks[7], *addrs.minimap_position)) {
            return false;
        }
        g_hooks = std::move(hooks);
        g_ready.store(true, std::memory_order_release);
        log::get()->info(
            "Ultrawide: Hor+ FOV and phone, markers, weapon wheel and minimap corrections installed");
        return true;
    }
} // namespace hooks
