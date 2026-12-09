// Gun blowback, ported from NexusTools ("Gun blowback fix", Sad Gamers).
//
// A weapon's blowback component (sub_7FFBFE4C1430(component, dt)) sums its
// queued shot kicks and writes the slide bone's translation straight into the
// skeleton pose (sub_7FFBFDDAADC0(skeleton, bone, translation)). That marks the
// bone for a model-space resolve (sub_7FFBFE945140(pose, bone)), which rebuilds
// it from the animation and throws the kick away, so the slide barely moves.
// Remember each written translation and put it back after that resolve.
//
// It also locks the slide back on an empty semi-automatic player weapon: the
// component's rest position (+2DCh) is pushed to 0.05 and its kick count forced
// on so the bone is written every frame, then eased forward after a reload.
#include "hooks/gun_blowback.hpp"

#include <cstring>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp"

#include "hooks/hooks.hpp"
#include "mem/hook.hpp"
#include "mem/inline_hook.hpp"

namespace hooks {
    namespace {
        using Tag = game::GunBlowbackHook;

        // Blowback component layout.
        constexpr std::uintptr_t kClipAmmo   = 0x98;  // int, rounds in the magazine
        constexpr std::uintptr_t kModel      = 0x10;  // -> {model key, count}
        constexpr std::uintptr_t kRestY      = 0x2DC; // float, slide rest position
        constexpr std::uintptr_t kKickHead   = 0x520; // kick list sentinel
        constexpr std::uintptr_t kKickFirst  = 0x528;
        constexpr std::uintptr_t kKickCount  = 0x530; // u64
        // Skeleton: the pose array the bone call writes into.
        constexpr std::uintptr_t kSkeletonPose = 0xB8;
        // Weapon holder -> weapon; weapon -> "held by a character" fields.
        constexpr std::uintptr_t kHolderWeapon = 0x158;
        constexpr std::uintptr_t kWeaponOwner  = 0x138;
        constexpr std::uintptr_t kWeaponSlot   = 0x128;

        constexpr float kLockedRestY  = 0.05f;
        constexpr float kReturnSpeed  = 0.32f; // rest units per second
        constexpr auto  kNoModel      = ~std::uintptr_t {0};

        template<typename T> auto read(std::uintptr_t at) -> T {
            T value;
            std::memcpy(&value, reinterpret_cast<const void *>(at), sizeof(T));
            return value;
        }
        template<typename T> void write(std::uintptr_t at, T value) {
            std::memcpy(reinterpret_cast<void *>(at), &value, sizeof(T));
        }

        struct LockedSlide {
            std::uintptr_t component;
            float          rest_y;
            std::uintptr_t model;
        };
        struct WrittenBone {
            std::uint64_t  offset; // 32 * bone
            std::uintptr_t pose;
            std::array<float, 4> translation;
        };

        using WeaponGetter = std::uint32_t(__fastcall *)(std::uintptr_t weapon);

        safetyhook::InlineHook g_update_hook;
        safetyhook::InlineHook g_resolve_hook;
        safetyhook::InlineHook g_holder_hook;
        mem::MidHook           g_bone_call_hook;
        WeaponGetter           g_clip_ammo = nullptr;
        WeaponGetter           g_fire_mode = nullptr;
        std::atomic<bool>      g_ready {false};

        // Player weapon state, refreshed by the holder update every frame.
        std::atomic<bool>          g_player_weapon {false};
        std::atomic<std::uint32_t> g_weapon_ammo {1};
        std::atomic<std::uint32_t> g_weapon_mode {2};
        std::atomic<std::uintptr_t> g_model {kNoModel};
        std::atomic<float>          g_dt {1.0f / 30.0f};

        std::mutex               g_slides_lock;
        std::vector<LockedSlide> g_slides;
        std::mutex               g_bones_lock;
        std::vector<WrittenBone> g_bones;
        std::atomic<std::size_t> g_bone_count {0};

        auto enabled() -> bool {
            return g_ready.load(std::memory_order_acquire) && registry().enabled<Tag>();
        }

        auto model_key(std::uintptr_t component) -> std::uintptr_t {
            const auto model = read<std::uintptr_t>(component + kModel);
            if (model == 0 || read<std::uint64_t>(model + 8) == 0) {
                return kNoModel;
            }
            return read<std::uintptr_t>(model);
        }

        // Keep the kick count honest: NexusTools only flips its low byte.
        auto kick_list_length(std::uintptr_t component) -> std::uint64_t {
            std::uint64_t  n    = 0;
            std::uintptr_t node = read<std::uintptr_t>(component + kKickFirst);
            while (node != component + kKickHead && node != 0 && n < 256) {
                node = read<std::uintptr_t>(node + 8);
                ++n;
            }
            return n;
        }

        void set_forced(std::uintptr_t component, bool forced) {
            const auto queued = kick_list_length(component);
            write<std::uint64_t>(component + kKickCount, forced ? std::max<std::uint64_t>(queued, 1) : queued);
        }

        // Ease each locked slide forward once the magazine has rounds again.
        void update_slides(float dt, bool active) {
            std::scoped_lock lock(g_slides_lock);
            std::erase_if(g_slides, [&](const LockedSlide &s) {
                if (model_key(s.component) != s.model) {
                    return true; // the weapon was swapped out or released
                }
                if (!active) {
                    write<float>(s.component + kRestY, s.rest_y);
                    set_forced(s.component, false);
                    return true;
                }
                if (read<std::int32_t>(s.component + kClipAmmo) == 0) {
                    set_forced(s.component, true);
                    write<float>(s.component + kRestY, kLockedRestY);
                    return false;
                }
                const float current = read<float>(s.component + kRestY);
                if (s.rest_y > current) {
                    set_forced(s.component, true);
                    write<float>(s.component + kRestY, std::min(current + dt * kReturnSpeed, s.rest_y));
                    return false;
                }
                write<float>(s.component + kRestY, s.rest_y);
                set_forced(s.component, false);
                return true;
            });
        }

        void lock_if_empty(std::uintptr_t component, std::uintptr_t model) {
            if (!g_player_weapon.load() || g_weapon_mode.load() != 0 || model == kNoModel) {
                return;
            }
            if (read<std::int32_t>(component + kClipAmmo) != 0 || g_weapon_ammo.load() != 0) {
                return;
            }
            std::scoped_lock lock(g_slides_lock);
            const bool known = std::ranges::any_of(g_slides, [&](const LockedSlide &s) {
                return s.component == component && s.model == model;
            });
            if (!known) {
                g_slides.push_back({component, read<float>(component + kRestY), model});
            }
        }

        // Player weapon holder update (sub_7FFBFEE4D930(holder)).
        auto __fastcall detour_holder(std::uintptr_t holder) -> std::uint64_t {
            const bool active = enabled();
            if (active) {
                if (const auto weapon = read<std::uintptr_t>(holder + kHolderWeapon)) {
                    g_weapon_ammo.store(g_clip_ammo(weapon));
                    g_player_weapon.store(read<std::uint8_t>(weapon + kWeaponOwner) != 0 ||
                                          read<std::int32_t>(weapon + kWeaponSlot) != -1);
                    g_weapon_mode.store(g_fire_mode(weapon));
                }
            }
            update_slides(g_dt.load(), active);
            return g_holder_hook.call<std::uint64_t>(holder);
        }

        // Blowback component update (sub_7FFBFE4C1430(component, dt)).
        auto __fastcall detour_update(std::uintptr_t component, float dt) -> std::uint64_t {
            if (dt > 0.0f && dt < 1.0f) {
                g_dt.store(dt);
            }
            if (enabled()) {
                const auto model = model_key(component);
                if (model != kNoModel) {
                    g_model.store(model);
                    lock_if_empty(component, model);
                }
            }
            return g_update_hook.call<std::uint64_t>(component, dt);
        }

        // At the blowback update's bone call: RCX skeleton, EDX bone, R8 translation.
        struct RecordBone {
            static constexpr std::string_view name = "GunBlowback";

            void operator()(mem::Registers &regs) const {
                if (!enabled() || g_model.load() == kNoModel) {
                    return;
                }
                const auto offset = std::uint64_t {32} * static_cast<std::uint32_t>(regs.rdx);
                const auto pose   = read<std::uintptr_t>(regs.rcx + kSkeletonPose);
                std::array<float, 4> translation {};
                std::memcpy(translation.data(), reinterpret_cast<const void *>(regs.r8), sizeof(translation));
                std::scoped_lock lock(g_bones_lock);
                auto it = std::ranges::find_if(g_bones, [&](const WrittenBone &b) {
                    return b.offset == offset && b.pose == pose;
                });
                if (it != g_bones.end()) {
                    it->translation = translation;
                } else if (g_bones.size() < 64) {
                    g_bones.push_back({offset, pose, translation});
                    g_bone_count.store(g_bones.size());
                }
            }
        };

        // Bone model-space resolve (sub_7FFBFE945140(pose, bone)).
        auto __fastcall detour_resolve(std::uintptr_t pose, std::uint32_t bone) -> std::uintptr_t {
            const auto result = g_resolve_hook.call<std::uintptr_t>(pose, bone);
            if (g_bone_count.load(std::memory_order_relaxed) == 0 || !enabled()) {
                return result;
            }
            const auto model  = read<std::uintptr_t>(pose + 0x10);
            const auto offset = std::uint64_t {32} * bone;
            if (model == 0) {
                return result;
            }
            std::scoped_lock lock(g_bones_lock);
            std::erase_if(g_bones, [&](const WrittenBone &b) {
                if (b.offset != offset || b.pose != model) {
                    return false;
                }
                std::memcpy(reinterpret_cast<void *>(model + offset + 16), b.translation.data(),
                            sizeof(b.translation));
                return true;
            });
            g_bone_count.store(g_bones.size());
            return result;
        }
    } // namespace

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        g_clip_ammo = reinterpret_cast<WeaponGetter>(*addrs.weapon_clip_ammo);
        g_fire_mode = reinterpret_cast<WeaponGetter>(*addrs.weapon_fire_mode);
        auto bone_call = mem::make_hook<RecordBone>(*addrs.blowback_bone_call);
        if (!bone_call) {
            log::get()->error("GunBlowback: {}", bone_call.error());
            return false;
        }
        g_bone_call_hook = std::move(*bone_call);
        if (!mem::arm_inline(g_resolve_hook, reinterpret_cast<void *>(*addrs.bone_resolve),
                             reinterpret_cast<void *>(&detour_resolve)) ||
            !mem::arm_inline(g_update_hook, reinterpret_cast<void *>(*addrs.blowback_update),
                             reinterpret_cast<void *>(&detour_update)) ||
            !mem::arm_inline(g_holder_hook, reinterpret_cast<void *>(*addrs.weapon_holder_update),
                             reinterpret_cast<void *>(&detour_holder))) {
            log::get()->error("GunBlowback: could not hook the weapon updates");
            return false;
        }
        g_ready.store(true, std::memory_order_release);
        log::get()->info("GunBlowback: slide blowback kept through bone resolves (live toggle)");
        return true;
    }
} // namespace hooks
