// The engine advances cloth by 1/30 s on every rendered frame. Run its solver at
// a real 30 Hz instead, and interpolate its results for the frames in between.
// Timing compensation site from cagil99's High FPS Coat Physics Fix v0.4.1.
// https://www.nexusmods.com/watchdogs/mods/619
#include "hooks/coat_physics.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp"

#include "hooks/hooks.hpp"
#include "mem/hook.hpp"

namespace hooks {
    namespace {
        using Tag = game::CoatPhysicsHook;

        constexpr float kReferenceRate = 30.0f;
        // Frames longer than this keep the native step, so a 30 FPS cap with
        // jitter doesn't alternate between the two paths.
        constexpr float       kNativeFrame  = 1.0f / 32.0f;
        constexpr std::size_t kStateSize    = 0x170;
        constexpr unsigned    kMaxParticles = 4096;

        safetyhook::InlineHook g_step_hook;
        // Pose reconstruction per motion type: cloth sheet, chain, single jiggle bone.
        constexpr unsigned                         kTypes = 3;
        std::array<safetyhook::InlineHook, kTypes> g_pose_hooks;
        using ClothStep = void (*)(void *, void *, void *, void *, void *);
        using ClothPose = void (*)(void *, void *);
        ClothStep                     g_original_step = nullptr;
        std::array<ClothPose, kTypes> g_original_pose {};
        mem::MidHook                  g_compensation_hook;
        const float                  *g_original_compensation = nullptr;
        std::atomic<bool>             g_ready {false};

        template<typename T>
        auto field(void *object, std::size_t offset) -> T & {
            return *reinterpret_cast<T *>(static_cast<std::uint8_t *>(object) + offset);
        }

        using Clock  = std::chrono::steady_clock;
        using Vector = std::array<float, 3>;

        struct Samples {
            std::vector<Vector> older, previous, current;

            void resize(std::size_t count) {
                older.resize(count);
                previous.resize(count);
                current.resize(count);
            }
            void shift() {
                older.swap(previous);
                previous.swap(current);
            }
            void restart() { older = previous = current; }
        };

        // Displayed cloth trails the solver, so what it is measured against matters.
        // Tight cloth moves with its animated bones. Loose cloth hangs back from them
        // and cancels their motion, which a delayed bone-relative offset would double.
        // It keeps its own motion from its attachment points instead. Each piece
        // blends the two by how well they predict its solves.
        struct ClothHistory {
            Samples              bone, loose;
            float                bone_error = 0, loose_error = 0;
            unsigned             count = 0;
            float                phase = 0; // 30 Hz ticks elapsed since the last solve
            bool                 valid = false;
            std::array<float, 9> rotation {}; // root rotation since the last solve
            // Root velocity since the last solve, weighted by frame time: the drag
            // target (state 0xC0) and the true velocity (0xD0).
            std::array<float, 6> velocity {};
            float                velocity_time = 0;
            Clock::time_point    seen {};
        };

        auto distance(const Vector &a, const Vector &b) -> float {
            return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
        }

        auto bone_weight(const ClothHistory &history) -> float {
            const float bone  = history.bone_error * history.bone_error;
            const float loose = history.loose_error * history.loose_error;
            return bone + loose > 0 ? loose / (bone + loose) : 1.0f;
        }

        struct TickContext {
            void                      *cloth;
            ClothHistory              *history;
            const std::vector<bool>   *anchored;
            std::vector<std::uint8_t> *snapshot;
            bool                       tick;
            std::array<float, 9>       turn {}; // this frame's root rotation
        };

        thread_local TickContext *g_active = nullptr;

        // Pose reconstruction leaves each point's surface normal here, and the next
        // solve aims air drag with it. The displayed pose lags, and drag aimed by
        // an older normal feeds the flapping, so solves must see their own normals.
        thread_local std::vector<std::array<float, 4>> g_normals;

        void copy_normals(void *cloth, bool restore) {
            auto          *output = field<std::uint8_t *>(cloth, 0xA0);
            const unsigned count  = output != nullptr ? field<unsigned>(cloth, 0xA8) : 0;
            if (!restore) {
                g_normals.resize(count);
            }
            for (unsigned i = 0; i < count && i < g_normals.size(); ++i) {
                if (restore) {
                    std::memcpy(output + i * 64 + 0x20, g_normals[i].data(), 16);
                } else {
                    std::memcpy(g_normals[i].data(), output + i * 64 + 0x20, 16);
                }
            }
        }

        std::mutex                                                g_history_mutex;
        std::unordered_map<void *, std::shared_ptr<ClothHistory>> g_histories;

        auto find_history(void *particles, Clock::time_point now) -> std::shared_ptr<ClothHistory> {
            static Clock::time_point last_sweep = now;
            const std::scoped_lock   lock(g_history_mutex);
            if (now - last_sweep > std::chrono::seconds(10)) {
                last_sweep = now;
                std::erase_if(g_histories, [now](const auto &entry) {
                    return now - entry.second->seen > std::chrono::seconds(5);
                });
            }
            auto &entry = g_histories[particles];
            if (!entry) {
                entry = std::make_shared<ClothHistory>();
            }
            return entry;
        }

        auto to_local(std::uint8_t *bone, std::uint8_t *particle) -> Vector {
            Vector result {};
            for (unsigned row = 0; row < 3; ++row) {
                for (unsigned axis = 0; axis < 3; ++axis) {
                    result[row] +=
                        field<float>(bone, row * 16 + axis * 4) *
                        (field<float>(particle, axis * 4) - field<float>(bone, 0x30 + axis * 4));
                }
            }
            return result;
        }

        auto from_local(std::uint8_t *bone, const Vector &local) -> Vector {
            Vector result {};
            for (unsigned axis = 0; axis < 3; ++axis) {
                result[axis] = field<float>(bone, 0x30 + axis * 4);
                for (unsigned row = 0; row < 3; ++row) {
                    result[axis] += field<float>(bone, row * 16 + axis * 4) * local[row];
                }
            }
            return result;
        }

        // Runs after the solve, before pose reconstruction.
        template<unsigned Type>
        void detour_pose(void *cloth, void *state) {
            if (auto *context = g_active; context != nullptr && context->cloth == cloth) {
                auto      &history   = *context->history;
                auto      *particles = field<std::uint8_t *>(cloth, 0x90);
                auto      *bones     = field<std::uint8_t *>(cloth, 0xB0);
                const auto count     = history.count;
                // Where the cloth is attached this frame.
                Vector   anchor {};
                unsigned anchors = 0;
                for (unsigned i = 0; i < count; ++i) {
                    if ((*context->anchored)[i]) {
                        ++anchors;
                        for (unsigned axis = 0; axis < 3; ++axis) {
                            anchor[axis] += field<float>(particles + i * 64, axis * 4);
                        }
                    }
                }
                for (auto &value : anchor) {
                    value /= static_cast<float>(std::max(anchors, 1u));
                }
                // Loose offsets hold still in the world while the character turns.
                for (auto *samples :
                     {&history.loose.older, &history.loose.previous, &history.loose.current}) {
                    for (auto &offset : *samples) {
                        Vector turned {};
                        for (unsigned axis = 0; axis < 3; ++axis) {
                            for (unsigned row = 0; row < 3; ++row) {
                                turned[axis] += offset[row] * context->turn[row * 3 + axis];
                            }
                        }
                        offset = turned;
                    }
                }
                if (context->tick) {
                    // The real solver state. The caller puts it back once the
                    // interpolated pose has been written to the skeleton.
                    std::memcpy(context->snapshot->data(), particles, std::size_t {count} * 64);
                    g_original_pose[Type](cloth, state);
                    copy_normals(cloth, false);
                    float bone_error = 0, loose_error = 0;
                    if (history.valid) {
                        for (unsigned i = 0; i < count; ++i) {
                            if ((*context->anchored)[i]) {
                                continue;
                            }
                            Vector solved {}, loose {};
                            for (unsigned axis = 0; axis < 3; ++axis) {
                                solved[axis] = field<float>(particles + i * 64, axis * 4);
                                loose[axis]  = history.loose.current[i][axis] + anchor[axis];
                            }
                            const float a =
                                distance(solved,
                                         from_local(bones + i * 80, history.bone.current[i]));
                            const float b = distance(solved, loose);
                            bone_error += a * a;
                            loose_error += b * b;
                        }
                        // Remembers about two seconds.
                        constexpr float kKeep = 0.985f;
                        history.bone_error    = history.bone_error * kKeep + bone_error;
                        history.loose_error   = history.loose_error * kKeep + loose_error;
                    }
                    history.bone.shift();
                    history.loose.shift();
                    for (unsigned i = 0; i < count; ++i) {
                        history.bone.current[i] = to_local(bones + i * 80, particles + i * 64);
                        for (unsigned axis = 0; axis < 3; ++axis) {
                            history.loose.current[i][axis] =
                                field<float>(particles + i * 64, axis * 4) - anchor[axis];
                        }
                    }
                    if (!history.valid) {
                        history.bone.restart();
                        history.loose.restart();
                        history.valid = true;
                    }
                }
                // Quadratic B-spline through the last three solves. Straight lines
                // between them would show a sharp change of direction at each tick.
                const float t      = history.phase;
                const float oldest = 0.5f * (1.0f - t) * (1.0f - t);
                const float newest = 0.5f * t * t;
                const float middle = 1.0f - oldest - newest;
                const float weight = bone_weight(history);
                for (unsigned i = 0; i < count; ++i) {
                    if ((*context->anchored)[i]) {
                        continue;
                    }
                    const auto curve = [&](const Samples &samples) {
                        Vector at {};
                        for (unsigned axis = 0; axis < 3; ++axis) {
                            at[axis] = oldest * samples.older[i][axis] +
                                       middle * samples.previous[i][axis] +
                                       newest * samples.current[i][axis];
                        }
                        return at;
                    };
                    const auto tight = from_local(bones + i * 80, curve(history.bone));
                    const auto loose = curve(history.loose);
                    for (unsigned axis = 0; axis < 3; ++axis) {
                        field<float>(particles + i * 64, axis * 4) =
                            weight * tight[axis] + (1.0f - weight) * (loose[axis] + anchor[axis]);
                    }
                }
                g_original_pose[Type](cloth, state);
                return;
            }
            g_original_pose[Type](cloth, state);
        }

        void detour_step(void *cloth, void *state, void *bones, void *extra, void *collision) {
            const auto original = [&] {
                g_original_step(cloth, state, bones, extra, collision);
            };
            if (!g_ready.load(std::memory_order_acquire) || !registry().enabled<Tag>() ||
                g_active != nullptr) {
                original();
                return;
            }
            const float    frame        = field<float>(state, 0x134);
            const float    current_step = field<float>(state, 0x130);
            const unsigned count        = field<unsigned>(cloth, 0x98);
            const unsigned attachments  = field<unsigned>(cloth, 0xF8);
            // Reset and teleport frames (0x152) stay native. A missed frame also
            // drops the history, through the age check below.
            const unsigned type = field<unsigned>(cloth, 0x38);
            if (type >= kTypes || g_original_pose[type] == nullptr || count == 0 ||
                count > kMaxParticles || count > field<unsigned>(cloth, 0xB8) ||
                attachments > kMaxParticles || !(frame > 0) || !(current_step > 0) ||
                !std::isfinite(frame) || !std::isfinite(current_step)) {
                original();
                return;
            }
            auto *particles = field<std::uint8_t *>(cloth, 0x90);
            auto *binds     = field<std::uint8_t *>(cloth, 0xF0);
            if (particles == nullptr || field<void *>(cloth, 0xB0) == nullptr ||
                (attachments != 0 && binds == nullptr)) {
                original();
                return;
            }
            // Frame time is already slowed by Focus, and the step is slowed again.
            const float time_scale = std::clamp(current_step / frame, 0.01f, 1.0f);
            const float elapsed    = frame / time_scale;
            const auto  now        = Clock::now();

            thread_local std::vector<std::uint8_t> snapshot;
            thread_local std::vector<bool>         anchored;
            std::shared_ptr<ClothHistory>          history;
            try {
                history = find_history(particles, now);
                snapshot.resize(std::size_t {count} * 64);
                anchored.assign(count, false);
                if (history->count != count) {
                    history->valid = false;
                    history->bone.resize(count);
                    history->loose.resize(count);
                    history->bone_error = history->loose_error = 0;
                    history->count                             = count;
                }
            } catch (...) {
                original();
                return;
            }
            const bool stale = now - history->seen > std::chrono::milliseconds(200);
            history->seen    = now;
            if (elapsed >= kNativeFrame || field<std::uint8_t>(state, 0x152) != 0) {
                history->valid = false;
                original();
                return;
            }
            constexpr std::array<float, 9> identity {1, 0, 0, 0, 1, 0, 0, 0, 1};
            if (stale || !history->valid) {
                history->valid         = false;
                history->phase         = 1.0f; // solve now
                history->rotation      = identity;
                history->velocity      = {};
                history->velocity_time = 0;
            } else {
                history->phase += elapsed * kReferenceRate;
            }
            // Row vectors: this frame's root rotation applies after earlier ones.
            std::array<float, 9> rotation {};
            for (unsigned row = 0; row < 3; ++row) {
                for (unsigned axis = 0; axis < 3; ++axis) {
                    for (unsigned k = 0; k < 3; ++k) {
                        rotation[row * 3 + axis] += history->rotation[row * 3 + k] *
                                                    field<float>(state, 0x80 + k * 16 + axis * 4);
                    }
                }
            }
            for (unsigned i = 0; i < 6; ++i) {
                history->velocity[i] += frame * field<float>(state, 0xC0 + i / 3 * 16 + i % 3 * 4);
            }
            history->velocity_time += frame;
            std::array<float, 6> velocity {};
            for (unsigned i = 0; i < 6; ++i) {
                velocity[i] = history->velocity[i] / history->velocity_time;
            }
            const bool tick = history->phase >= 0.9999f;
            if (tick) {
                history->velocity      = {};
                history->velocity_time = 0;
                history->phase         = std::clamp(history->phase - 1.0f, 0.0f, 0.9999f);
                history->rotation      = identity;
            } else {
                history->rotation = rotation;
            }

            for (unsigned i = 0; i < count; ++i) {
                anchored[i] = field<unsigned>(particles + i * 64, 0x38) != 0;
            }
            // Some animated attachments don't carry the ordinary pinned flag.
            for (unsigned i = 0; i < attachments; ++i) {
                const unsigned index = field<unsigned>(binds + i * 128, 4);
                if (index < count) {
                    anchored[index] = true;
                }
            }
            // The same inputs the engine would build for one 30 FPS frame. A 30 FPS
            // frame averages root velocity over 33 ms, and loose cloth shows the
            // jitter of anything shorter. Root translation is -step * drag velocity.
            const float                                      step = time_scale / kReferenceRate;
            alignas(16) std::array<std::uint8_t, kStateSize> local;
            std::memcpy(local.data(), state, local.size());
            field<float>(local.data(), 0x130) = step;
            for (unsigned axis = 0; axis < 3; ++axis) {
                for (unsigned row = 0; row < 3; ++row) {
                    field<float>(local.data(), 0x80 + row * 16 + axis * 4) =
                        rotation[row * 3 + axis];
                }
                field<float>(local.data(), 0xB0 + axis * 4) = -step * velocity[axis];
                field<float>(local.data(), 0xC0 + axis * 4) = velocity[axis];
                field<float>(local.data(), 0xD0 + axis * 4) = velocity[axis + 3];
            }
            // Range limits remember each particle's last solved position and damp
            // toward it, so they are solver state as much as the particles are.
            struct Limits {
                std::size_t offset, stride;
            };
            constexpr std::array<Limits, 3>        limits {{{0x140, 48}, {0x150, 48}, {0x160, 64}}};
            thread_local std::vector<std::uint8_t> limit_snapshot;
            const auto                             copy_limits = [&](bool restore) {
                std::size_t used = 0;
                for (const auto &[offset, stride] : limits) {
                    auto             *data = field<std::uint8_t *>(cloth, offset);
                    const std::size_t size = field<unsigned>(cloth, offset + 8) * stride;
                    if (data == nullptr || size == 0) {
                        continue;
                    }
                    if (restore) {
                        std::memcpy(data, limit_snapshot.data() + used, size);
                    } else {
                        std::memcpy(limit_snapshot.data() + used, data, size);
                    }
                    used += size;
                }
            };
            // Between ticks the solve only refreshes the animated pose, pins and
            // colliders. Its results are discarded.
            if (!tick) {
                std::size_t size = 0;
                for (const auto &[offset, stride] : limits) {
                    const auto entries = field<unsigned>(cloth, offset + 8);
                    size += (field<void *>(cloth, offset) != nullptr ? entries : 0) * stride;
                }
                limit_snapshot.resize(size);
                std::memcpy(snapshot.data(), particles, snapshot.size());
                copy_limits(false);
                copy_normals(cloth, false);
            }
            TickContext context {cloth, history.get(), &anchored, &snapshot, tick};
            for (unsigned i = 0; i < 9; ++i) {
                context.turn[i] = field<float>(state, 0x80 + i / 3 * 16 + i % 3 * 4);
            }
            // Keep this solve consistent even if Enabled changes while it runs.
            struct ActiveTick {
                explicit ActiveTick(TickContext &current) { g_active = &current; }
                ~ActiveTick() { g_active = nullptr; }
            } active(context);
            g_original_step(cloth, local.data(), bones, extra, collision);
            std::memcpy(particles, snapshot.data(), snapshot.size());
            copy_normals(cloth, true);
            if (!tick) {
                copy_limits(true);
            }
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
        std::memcpy(&displacement, bytes + 4, sizeof(displacement));
        g_original_compensation = reinterpret_cast<const float *>(
            compensation + 8 + static_cast<std::intptr_t>(displacement));
        if (!std::isfinite(*g_original_compensation) ||
            std::abs(*g_original_compensation - 1.0f / kReferenceRate) > 0.00001f) {
            log::get()->error("CoatPhysics: unexpected secondary-motion timing scale");
            return false;
        }
        // The type dispatch: type 2's call, then type 1's, then type 0's, 13 bytes
        // apart. Only type 0's is required.
        constexpr std::array<ClothPose, kTypes> detours {&detour_pose<0>,
                                                         &detour_pose<1>,
                                                         &detour_pose<2>};
        const auto                              release = [] {
            g_step_hook = {};
            for (unsigned type = 0; type < kTypes; ++type) {
                g_pose_hooks[type]    = {};
                g_original_pose[type] = nullptr;
            }
        };
        for (unsigned type = 0; type < kTypes; ++type) {
            const auto site = call - type * std::uintptr_t {13};
            // mov rdx,rsi; mov rcx,rdi; call
            if (std::memcmp(reinterpret_cast<const void *>(site - 6),
                            "\x48\x8B\xD6\x48\x8B\xCF\xE8",
                            7) != 0) {
                log::get()->warn("CoatPhysics: motion type {} not found", type);
                continue;
            }
            std::memcpy(&displacement,
                        reinterpret_cast<const void *>(site + 1),
                        sizeof(displacement));
            auto hook = safetyhook::InlineHook::create(
                reinterpret_cast<void *>(site + 5 + static_cast<std::intptr_t>(displacement)),
                reinterpret_cast<void *>(detours[type]),
                safetyhook::InlineHook::StartDisabled);
            if (!hook) {
                log::get()->error("CoatPhysics: could not hook motion type {}", type);
                continue;
            }
            g_pose_hooks[type]    = std::move(*hook);
            g_original_pose[type] = g_pose_hooks[type].original<ClothPose>();
            if (!g_pose_hooks[type].enable()) {
                g_pose_hooks[type]    = {};
                g_original_pose[type] = nullptr;
            }
        }
        if (g_original_pose[0] == nullptr) {
            release();
            log::get()->error("CoatPhysics: could not hook mesh-cloth pose reconstruction");
            return false;
        }
        auto step_hook = safetyhook::InlineHook::create(reinterpret_cast<void *>(*addrs.cloth_step),
                                                        reinterpret_cast<void *>(&detour_step),
                                                        safetyhook::InlineHook::StartDisabled);
        if (!step_hook) {
            release();
            log::get()->error("CoatPhysics: could not hook mesh-cloth stepping");
            return false;
        }
        g_step_hook = std::move(*step_hook);
        // These hooks stay installed for the process lifetime. Calling their
        // immutable trampolines directly keeps cloth jobs parallel and permits
        // nested solves, without holding SafetyHook's per-hook call mutex.
        g_original_step = g_step_hook.original<ClothStep>();
        if (!g_step_hook.enable()) {
            release();
            log::get()->error("CoatPhysics: could not enable the mesh-cloth hooks");
            return false;
        }
        // Use the same real-handle protection path as our other WD byte edits.
        mem::set_protect_method(mem::ProtectMethod::nt_protect);
        auto movement = mem::make_hook<MovementCompensation>(compensation, compensation + 8);
        if (!movement) {
            release();
            log::get()->error("CoatPhysics: {}", movement.error());
            return false;
        }
        g_compensation_hook = std::move(*movement);
        g_ready.store(true, std::memory_order_release);
        log::get()->info("CoatPhysics: 30 Hz cloth with smooth interpolation (live toggle)");
        return true;
    }
} // namespace hooks
