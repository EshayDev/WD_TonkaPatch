#include "hooks/texture_streaming.hpp"

#include <cstdint>

#include <atomic>
#include <format>
#include <string>

#include <Windows.h>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp" // IWYU pragma: keep

#include "hooks/hooks.hpp"

namespace hooks {
    namespace {
        using Tag = game::TextureStreamingHook;

        // Mip upload for a streamed texture (sub_7FFBFDF8C7C0), the only
        // caller of the staging acquire.
        safetyhook::InlineHook g_upload_hook;
        // Takes a mapped staging texture from the pool, creating a batch on
        // a miss (sub_7FFBFDF892C0). Returning 0 sends the upload down the
        // game's UpdateSubresource path.
        safetyhook::InlineHook g_acquire_hook;

        constexpr int max_slow_lines = 400;

        struct Mapped {
            void         *data;
            std::uint32_t row_pitch;
            std::uint32_t depth_pitch;
        };

        // Per upload, filled by the acquire calls it makes on this thread.
        struct UploadState {
            std::int64_t  acquire_ticks {0};
            std::uint64_t bytes {0};
            std::uint32_t width {0}, height {0}, format {0};
        };
        thread_local UploadState *t_upload = nullptr;
        bool                      g_direct = true;

        std::atomic<int>           g_slow_lines {0};
        std::atomic<std::uint64_t> g_uploads {0}, g_slow {0};
        std::atomic<std::int64_t>  g_total_ticks {0}, g_last_summary {0};

        auto qpc() -> std::int64_t {
            LARGE_INTEGER v {};
            QueryPerformanceCounter(&v);
            return v.QuadPart;
        }

        auto to_ms(std::int64_t ticks) -> double {
            static const double f = [] {
                LARGE_INTEGER v {};
                QueryPerformanceFrequency(&v);
                return static_cast<double>(v.QuadPart);
            }();
            return static_cast<double>(ticks) * 1000.0 / f;
        }

        void note(const std::uint32_t *desc) {
            if (UploadState *u = t_upload; u != nullptr) {
                u->width  = desc[0];
                u->height = desc[1];
                u->format = desc[4];
            }
        }

        auto detour_acquire(std::uintptr_t       mgr,
                            Mapped              *out,
                            const std::uint32_t *desc,
                            std::uint32_t        count) -> std::uintptr_t {
            note(desc);
            if (g_direct) {
                return 0;
            }
            const std::int64_t   t0  = qpc();
            const std::uintptr_t tex = g_acquire_hook.call<std::uintptr_t>(mgr, out, desc, count);
            if (UploadState *u = t_upload; u != nullptr) {
                u->acquire_ticks += qpc() - t0;
                if (tex != 0 && out != nullptr) {
                    u->bytes += out->depth_pitch;
                }
            }
            return tex;
        }

        auto detour_upload(std::uintptr_t a1,
                           std::uintptr_t a2,
                           std::uintptr_t a3,
                           std::uintptr_t a4,
                           std::uintptr_t a5,
                           std::uintptr_t a6,
                           std::uintptr_t a7,
                           std::uintptr_t a8) -> std::uint8_t {
            UploadState  state;
            UploadState *prev     = t_upload;
            t_upload              = &state;
            const std::int64_t t0 = qpc();
            const std::uint8_t r = g_upload_hook.call<std::uint8_t>(a1, a2, a3, a4, a5, a6, a7, a8);
            const std::int64_t now = qpc();
            t_upload               = prev;

            const std::int64_t dt = now - t0;
            g_uploads.fetch_add(1, std::memory_order_relaxed);
            g_total_ticks.fetch_add(dt, std::memory_order_relaxed);
            const double ms = to_ms(dt);
            if (ms >= static_cast<double>(registry().config<Tag>().slow_ms.get())) {
                g_slow.fetch_add(1, std::memory_order_relaxed);
                if (g_slow_lines.fetch_add(1) < max_slow_lines) {
                    if (g_direct) {
                        log::get()->info(
                            "TextureStreaming: slow upload {:.1f} ms on tid {}: {}x{} format {}",
                            ms,
                            GetCurrentThreadId(),
                            state.width,
                            state.height,
                            state.format);
                    } else {
                        const double acq = to_ms(state.acquire_ticks);
                        log::get()->info(
                            "TextureStreaming: slow upload {:.1f} ms on tid {}: {}x{} format {}, "
                            "{:.1f} MB staged; acquire {:.1f} ms, copy {:.1f} ms",
                            ms,
                            GetCurrentThreadId(),
                            state.width,
                            state.height,
                            state.format,
                            static_cast<double>(state.bytes) / (1024.0 * 1024.0),
                            acq,
                            ms - acq);
                    }
                }
            }

            std::int64_t last = g_last_summary.load(std::memory_order_relaxed);
            if (last == 0) {
                g_last_summary.compare_exchange_strong(last, now);
            } else if (to_ms(now - last) >= 30000.0 &&
                       g_last_summary.compare_exchange_strong(last, now)) {
                log::get()->info("TextureStreaming: 30 s: {} uploads, {} slow, {:.1f} ms total",
                                 g_uploads.exchange(0),
                                 g_slow.exchange(0),
                                 to_ms(g_total_ticks.exchange(0)));
            }
            return r;
        }

        auto
            arm(safetyhook::InlineHook &slot, std::uintptr_t target, void *detour, const char *what)
                -> bool {
            auto result = safetyhook::InlineHook::create(reinterpret_cast<void *>(target), detour);
            if (!result) {
                log::get()->error("TextureStreaming: failed to hook {}", what);
                return false;
            }
            slot = std::move(*result);
            return true;
        }
    } // namespace

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        const auto &cfg    = registry().config<Tag>();
        g_direct           = cfg.direct_upload.get();
        const bool logging = cfg.log_uploads.get();
        if (!g_direct && !logging) {
            log::get()->info("TextureStreaming: nothing to do (DirectUpload and LogUploads off)");
            return true;
        }
        if (!arm(g_acquire_hook,
                 *addrs.staging_acquire,
                 reinterpret_cast<void *>(&detour_acquire),
                 "staging acquire")) {
            return false;
        }
        if (logging && !arm(g_upload_hook,
                            *addrs.texture_mip_upload,
                            reinterpret_cast<void *>(&detour_upload),
                            "mip upload")) {
            return false;
        }
        log::get()->info("TextureStreaming: on ({}{})",
                         g_direct ? "mips uploaded with UpdateSubresource, no staging textures"
                                  : "game's staging uploads",
                         logging ? std::format(", logging uploads >= {:.1f} ms", cfg.slow_ms.get())
                                 : std::string());
        return true;
    }
} // namespace hooks
