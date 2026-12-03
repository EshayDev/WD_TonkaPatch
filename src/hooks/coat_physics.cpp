// Fractional mesh-cloth update adapted from cagil99's High FPS Coat Physics Fix v0.4.1.
// https://www.nexusmods.com/watchdogs/mods/619
// Keeps its solver/root-motion algorithm; uses TonkaPatch's hooks and config.
#include "hooks/coat_physics.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <array>
#include <atomic>
#include <vector>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp"

#include "hooks/hooks.hpp"
#include "mem/hook.hpp"

namespace hooks {
    namespace {
        using Tag = game::CoatPhysicsHook;

        constexpr float       kReferenceRate = 30.0f;
        constexpr std::size_t kStateSize     = 0x170;
        constexpr unsigned    kMaxParticles  = 4096;

        safetyhook::InlineHook g_step_hook;
        safetyhook::InlineHook g_pose_hook;
        using ClothStep                   = void (*)(void *, void *, void *, void *, void *);
        using ClothPose                   = void (*)(void *, void *);
        ClothStep         g_original_step = nullptr;
        ClothPose         g_original_pose = nullptr;
        mem::MidHook      g_compensation_hook;
        const float      *g_original_compensation = nullptr;
        std::atomic<bool> g_ready {false};

        template<typename T>
        auto field(void *object, std::size_t offset) -> T & {
            return *reinterpret_cast<T *>(static_cast<std::uint8_t *>(object) + offset);
        }

        struct ParticleHistory {
            std::array<float, 3> position, velocity;
            bool                 anchored;
        };

        struct FractionContext {
            void                  *cloth;
            const ParticleHistory *previous;
            unsigned               count;
            float                  alpha, step;
        };

        thread_local FractionContext *g_active_fraction = nullptr;

        // Runs before mesh-cloth pose reconstruction. Attached particles must
        // follow their bones immediately; blend only free-particle motion.
        void detour_pose(void *cloth, void *state) {
            if (const auto *context = g_active_fraction;
                context != nullptr && context->cloth == cloth) {
                auto *particles = field<std::uint8_t *>(cloth, 0x90);
                for (unsigned i = 0; i < context->count; ++i) {
                    const auto &old = context->previous[i];
                    if (old.anchored) {
                        continue;
                    }
                    auto *particle = particles + i * 64;
                    for (unsigned axis = 0; axis < 3; ++axis) {
                        const float position = old.position[axis] +
                                               context->alpha * (field<float>(particle, axis * 4) -
                                                                 old.position[axis]);
                        const float velocity =
                            old.velocity[axis] +
                            context->alpha *
                                (field<float>(particle, 0x20 + axis * 4) - old.velocity[axis]);
                        field<float>(particle, axis * 4)        = position;
                        field<float>(particle, 0x20 + axis * 4) = velocity;
                        field<float>(particle, 0x10 + axis * 4) =
                            position - velocity * context->step;
                    }
                }
            }
            g_original_pose(cloth, state);
        }

        void detour_step(void *cloth, void *state, void *bones, void *extra, void *collision) {
            const auto original = [&] {
                g_original_step(cloth, state, bones, extra, collision);
            };
            if (!g_ready.load(std::memory_order_acquire) || !registry().enabled<Tag>() ||
                g_active_fraction != nullptr) {
                original();
                return;
            }
            const float    frame        = field<float>(state, 0x134);
            const float    current_step = field<float>(state, 0x130);
            const unsigned count        = field<unsigned>(cloth, 0x98);
            const unsigned attachments  = field<unsigned>(cloth, 0xF8);
            // Preserve native stepping at 30 FPS and below, and on reset/teleport
            // frames. Other secondary-motion types keep their own solvers.
            if (field<unsigned>(cloth, 0x38) != 0 || count == 0 || count > kMaxParticles ||
                attachments > kMaxParticles || !(frame > 0 && frame < 1.0f / kReferenceRate) ||
                !(current_step > 0) || !std::isfinite(frame) || !std::isfinite(current_step) ||
                field<std::uint8_t>(state, 0x152) != 0) {
                original();
                return;
            }
            const float alpha          = frame * kReferenceRate;
            const float reference_step = current_step / alpha;
            if (!(reference_step > 0 && reference_step <= 0.2f)) {
                original();
                return;
            }
            auto *particles = field<std::uint8_t *>(cloth, 0x90);
            auto *binds     = field<std::uint8_t *>(cloth, 0xF0);
            if (particles == nullptr || (attachments != 0 && binds == nullptr)) {
                original();
                return;
            }
            // Scratch is private to the worker and reused across cloth instances.
            thread_local std::vector<ParticleHistory> history;
            try {
                history.resize(count);
            } catch (...) {
                original();
                return;
            }
            for (unsigned i = 0; i < count; ++i) {
                auto *particle = particles + i * 64;
                auto &old      = history[i];
                old.anchored   = field<unsigned>(particle, 0x38) != 0;
                // Snapshot in the current root space so walking and turning
                // aren't slowed down along with the solver's free motion.
                for (unsigned axis = 0; axis < 3; ++axis) {
                    old.position[axis] = field<float>(state, 0xB0 + axis * 4);
                    old.velocity[axis] = 0;
                    for (unsigned basis = 0; basis < 3; ++basis) {
                        const float value = field<float>(state, 0x80 + basis * 16 + axis * 4);
                        old.position[axis] += value * field<float>(particle, basis * 4);
                        old.velocity[axis] += value * field<float>(particle, 0x20 + basis * 4);
                    }
                }
            }
            // Some animated attachments don't carry the ordinary pinned flag.
            for (unsigned i = 0; i < attachments; ++i) {
                const unsigned index = field<unsigned>(binds + i * 128, 4);
                if (index < count) {
                    history[index].anchored = true;
                }
            }
            alignas(16) std::array<std::uint8_t, kStateSize> local;
            std::memcpy(local.data(), state, local.size());
            field<float>(local.data(), 0x130) = reference_step;
            FractionContext context {cloth, history.data(), count, alpha, reference_step};
            // Keep this solve consistent even if Enabled changes while it runs.
            struct ActiveFraction {
                explicit ActiveFraction(FractionContext &current) { g_active_fraction = &current; }
                ~ActiveFraction() { g_active_fraction = nullptr; }
            } active(context);
            g_original_step(cloth, local.data(), bones, extra, collision);
        }

        struct MovementCompensation {
            static constexpr std::string_view name = "CoatPhysics";

            void operator()(mem::Registers &regs) const {
                // Replace MULSS xmm1,[1/30] with MULSS xmm1,xmm8 (frame dt).
                // This timing correction is shared by secondary-motion types,
                // matching the reference fix. Emulate the original when off.
                const float scale = g_ready.load(std::memory_order_acquire) &&
                                            registry().enabled<Tag>()
                                        ? regs.xmm8.f32[0]
                                        : *g_original_compensation;
                regs.xmm1.f32[0] *= scale;
            }
        };
    } // namespace

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        const auto  call         = *addrs.cloth_pose_call;
        const auto  compensation = *addrs.secondary_motion_compensation;
        const auto *bytes        = reinterpret_cast<const std::uint8_t *>(compensation);
        if (*reinterpret_cast<const std::uint8_t *>(call) != 0xE8 ||
            std::memcmp(bytes, "\xF3\x0F\x59\x0D", 4) != 0) {
            log::get()->error("CoatPhysics: unexpected pose call or compensation instruction");
            return false;
        }
        std::int32_t displacement;
        std::memcpy(&displacement, reinterpret_cast<const void *>(call + 1), sizeof(displacement));
        const auto pose = call + 5 + static_cast<std::intptr_t>(displacement);
        std::memcpy(&displacement, bytes + 4, sizeof(displacement));
        g_original_compensation = reinterpret_cast<const float *>(
            compensation + 8 + static_cast<std::intptr_t>(displacement));
        if (!std::isfinite(*g_original_compensation) ||
            std::abs(*g_original_compensation - 1.0f / kReferenceRate) > 0.00001f) {
            log::get()->error("CoatPhysics: unexpected secondary-motion timing scale");
            return false;
        }
        auto pose_hook = safetyhook::InlineHook::create(reinterpret_cast<void *>(pose),
                                                        reinterpret_cast<void *>(&detour_pose),
                                                        safetyhook::InlineHook::StartDisabled);
        if (!pose_hook) {
            log::get()->error("CoatPhysics: could not hook mesh-cloth pose reconstruction");
            return false;
        }
        auto step_hook = safetyhook::InlineHook::create(reinterpret_cast<void *>(*addrs.cloth_step),
                                                        reinterpret_cast<void *>(&detour_step),
                                                        safetyhook::InlineHook::StartDisabled);
        if (!step_hook) {
            log::get()->error("CoatPhysics: could not hook mesh-cloth stepping");
            return false;
        }
        g_pose_hook = std::move(*pose_hook);
        g_step_hook = std::move(*step_hook);
        // These hooks stay installed for the process lifetime. Calling their
        // immutable trampolines directly keeps cloth jobs parallel and permits
        // nested solves, without holding SafetyHook's per-hook call mutex.
        g_original_pose = g_pose_hook.original<ClothPose>();
        g_original_step = g_step_hook.original<ClothStep>();
        if (!g_pose_hook.enable() || !g_step_hook.enable()) {
            g_step_hook = {};
            g_pose_hook = {};
            log::get()->error("CoatPhysics: could not enable the mesh-cloth hooks");
            return false;
        }
        // Use the same real-handle protection path as our other WD byte edits.
        mem::set_protect_method(mem::ProtectMethod::nt_protect);
        auto movement = mem::make_hook<MovementCompensation>(compensation, compensation + 8);
        if (!movement) {
            g_step_hook = {};
            g_pose_hook = {};
            log::get()->error("CoatPhysics: {}", movement.error());
            return false;
        }
        g_compensation_hook = std::move(*movement);
        g_ready.store(true, std::memory_order_release);
        log::get()->info("CoatPhysics: fractional cloth motion above 30 FPS (live toggle)");
        return true;
    }
} // namespace hooks
