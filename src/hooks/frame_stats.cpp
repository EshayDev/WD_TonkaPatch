#include "hooks/frame_stats.hpp"

#include <cstddef>
#include <cstdint>

#include <algorithm>
#include <array>
#include <atomic>
#include <d3d11.h>
#include <format>
#include <intrin.h>
#include <mutex>
#include <string>
#include <vector>

#include <Windows.h>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp" // IWYU pragma: keep

#include "hooks/buffer_stats.hpp"
#ifdef WD_DXR_LAB
#include "hooks/dxr_lighting.hpp"
#include "hooks/dxr_contact.hpp"
#include "hooks/dxr_dynamic.hpp"
#include "hooks/dxr_stream.hpp"
#endif
#include "hooks/hooks.hpp"

namespace hooks {
    namespace {
        using Tag = game::FrameStatsHook;

        // What a frame created, by ID3D11Device vtable slot.
        enum Kind : std::size_t {
            Buffer,
            Texture2D,
            SRV,
            InputLayout,
            VS,
            GS,
            PS,
            HS,
            DS,
            CS,
            kKinds
        };
        constexpr std::array<const char *, kKinds> kind_names {
            "buffer", "texture2D", "SRV", "input layout", "VS", "GS", "PS", "HS", "DS", "CS"};

        auto qpc() -> std::int64_t {
            LARGE_INTEGER v {};
            QueryPerformanceCounter(&v);
            return v.QuadPart;
        }

        auto qpc_freq() -> double {
            static const double f = [] {
                LARGE_INTEGER v {};
                QueryPerformanceFrequency(&v);
                return static_cast<double>(v.QuadPart);
            }();
            return f;
        }

        auto to_ms(std::int64_t ticks) -> double {
            return static_cast<double>(ticks) * 1000.0 / qpc_freq();
        }

        struct Counters {
            std::array<std::atomic<std::uint32_t>, kKinds> count {};
            std::array<std::atomic<std::int64_t>, kKinds>  ticks {};
            // Ticks spent on the thread that presents.
            std::array<std::atomic<std::int64_t>, kKinds> render_ticks {};
        };

        struct Snapshot {
            std::array<std::uint32_t, kKinds> count {};
            std::array<std::int64_t, kKinds>  ticks {};
            std::array<std::int64_t, kKinds>  render_ticks {};

            void add(const Snapshot &o) {
                for (std::size_t i = 0; i < kKinds; ++i) {
                    count.at(i) += o.count.at(i);
                    ticks.at(i) += o.ticks.at(i);
                    render_ticks.at(i) += o.render_ticks.at(i);
                }
            }
        };

        Counters                            g_frame;
        std::atomic<DWORD>                  g_present_tid {0};
        std::atomic<bool>                   g_attached {false};
        std::vector<safetyhook::InlineHook> g_hooks;
        std::mutex                          g_hook_mutex;

        auto take(Counters &c) -> Snapshot {
            Snapshot s;
            for (std::size_t i = 0; i < kKinds; ++i) {
                s.count.at(i)        = c.count.at(i).exchange(0, std::memory_order_relaxed);
                s.ticks.at(i)        = c.ticks.at(i).exchange(0, std::memory_order_relaxed);
                s.render_ticks.at(i) = c.render_ticks.at(i).exchange(0, std::memory_order_relaxed);
            }
            return s;
        }

        void record(Kind k, std::int64_t ticks) {
            g_frame.count.at(k).fetch_add(1, std::memory_order_relaxed);
            g_frame.ticks.at(k).fetch_add(ticks, std::memory_order_relaxed);
            if (GetCurrentThreadId() == g_present_tid.load(std::memory_order_relaxed)) {
                g_frame.render_ticks.at(k).fetch_add(ticks, std::memory_order_relaxed);
            }
        }

        // One detour per vtable slot, forwarding the exact signature.
        template<Kind K, typename... Args>
        struct Create {
            static inline safetyhook::InlineHook hook;

            static auto STDMETHODCALLTYPE detour(ID3D11Device *dev, Args... args) -> HRESULT {
                // Hooks live until process exit. Avoid SafetyHook::call's mutex:
                // holding it around driver work serializes otherwise independent
                // worker threads and makes our profiler part of the bottleneck.
                const bool enabled = registry().enabled<Tag>();
#ifdef WD_DXR_LAB
                if constexpr (K == PS || K == VS || K == InputLayout) {
                    const auto start = enabled ? qpc() : 0;
                    const auto hr = hook.unsafe_call<HRESULT>(dev, args...);
                    if (enabled)
                        record(K, qpc() - start);
                    if (SUCCEEDED(hr)) {
                        if constexpr (K == PS) {
                            dxr_lab::identify(args...);
                            dxr_lab::tagContact(args...);
                            dxr_lab::tag_dynamic_ps(args...);
                        } else if constexpr (K == VS) {
                            dxr_lab::caster(args...);
                            dxr_lab::tag_dynamic_vs(args...);
                            dxr_lab::tag_stream(args...);
                        } else
                            dxr_lab::layout(args...);
                    }
                    return hr;
                }
#endif
                if (!enabled) {
                    return hook.unsafe_call<HRESULT>(dev, args...);
                }
                const std::int64_t t0    = qpc();
                const HRESULT      hr    = hook.unsafe_call<HRESULT>(dev, args...);
                const auto         ticks = qpc() - t0;
                record(K, ticks);
                if constexpr (K == Buffer) {
                    if (registry().config<Tag>().buffer_details.get() && SUCCEEDED(hr)) {
                        record_buffer(args..., _ReturnAddress(), ticks);
                    }
                }
                return hr;
            }

            static void record_buffer(const D3D11_BUFFER_DESC      *desc,
                                      const D3D11_SUBRESOURCE_DATA *data,
                                      void                        **out,
                                      void                         *caller,
                                      std::int64_t                  ticks) {
                if (desc != nullptr && out != nullptr && *out != nullptr) {
                    frame_stats::buffers::record(*desc, data != nullptr, caller, ticks);
                }
            }
        };

        using CreateBuffer =
            Create<Buffer, const D3D11_BUFFER_DESC *, const D3D11_SUBRESOURCE_DATA *, void **>;
        using CreateTexture2D =
            Create<Texture2D, const D3D11_TEXTURE2D_DESC *, const D3D11_SUBRESOURCE_DATA *, void **>;
        using CreateSRV =
            Create<SRV, ID3D11Resource *, const D3D11_SHADER_RESOURCE_VIEW_DESC *, void **>;
        using CreateLayout =
            Create<InputLayout, const D3D11_INPUT_ELEMENT_DESC *, UINT, const void *, SIZE_T, void **>;
        template<Kind K>
        using CreateShader = Create<K, const void *, SIZE_T, ID3D11ClassLinkage *, void **>;

        template<typename H>
        void patch(ID3D11Device *dev, std::size_t slot) {
            auto      **vtbl   = *reinterpret_cast<void ***>(dev);
            void *const target = vtbl[slot]; // NOLINT
            if (H::hook) {
                return;
            }
            auto result = safetyhook::InlineHook::create(target,
                                                         reinterpret_cast<void *>(&H::detour),
                                                         safetyhook::InlineHook::StartDisabled);
            if (!result) {
                log::get()->warn("FrameStats: could not hook device slot {}", slot);
                return;
            }
            H::hook = std::move(*result);
            if (!H::hook.enable()) {
                log::get()->warn("FrameStats: could not enable device slot {}", slot);
                H::hook.reset();
            }
        }

        // ---- Frame timing (present thread only) --------------------------------

        constexpr std::size_t median_window          = 120;
        constexpr int         spike_lines_per_window = 20;

        struct FrameState {
            std::int64_t                      last_begin {0};
            std::int64_t                      present_ticks {0}; // previous Present's duration
            std::int64_t                      begin_ticks {0};
            std::array<double, median_window> recent {};
            std::size_t                       recent_n {0};
            std::size_t                       recent_i {0};
            // Summary window.
            std::int64_t        window_start {0};
            std::vector<double> window_ms;
            double              window_present_ms {0.0};
            int                 window_spikes {0};
            int                 window_spike_lines {0};
            Snapshot            window_created;
        };
        FrameState g_state;

        auto median_ms() -> double {
            auto &s = g_state;
            if (s.recent_n == 0) {
                return 0.0;
            }
            std::array<double, median_window> tmp = s.recent;
            auto mid = tmp.begin() + static_cast<std::ptrdiff_t>(s.recent_n / 2);
            std::nth_element(tmp.begin(),
                             mid,
                             tmp.begin() + static_cast<std::ptrdiff_t>(s.recent_n));
            return *mid;
        }

        auto describe(const Snapshot &c) -> std::string {
            std::string out;
            for (std::size_t i = 0; i < kKinds; ++i) {
                if (c.count.at(i) == 0) {
                    continue;
                }
                out += std::format("{}{} {} ({:.1f} ms, {:.1f} on render thread)",
                                   out.empty() ? "" : ", ",
                                   kind_names.at(i),
                                   c.count.at(i),
                                   to_ms(c.ticks.at(i)),
                                   to_ms(c.render_ticks.at(i)));
            }
            return out.empty() ? "nothing" : out;
        }

        void summary(std::int64_t now) {
            auto &s = g_state;
            if (s.window_ms.empty()) {
                return;
            }
            std::vector<double> v = s.window_ms;
            std::ranges::sort(v);
            const double secs = to_ms(now - s.window_start) / 1000.0;
            double       sum  = 0.0;
            for (double x : v) {
                sum += x;
            }
            const auto pct = [&](double p) {
                return v.at(std::min(v.size() - 1,
                                     static_cast<std::size_t>(p * static_cast<double>(v.size()))));
            };
            log::get()->info(
                "FrameStats: {:.0f} s: {} frames, avg {:.2f} ms ({:.0f} fps), median {:.2f}, 99% {:.2f}, "
                "99.9% {:.2f}, max {:.2f} ms; {} spikes; Present blocked {:.1f} ms total; created {}",
                secs,
                v.size(),
                sum / static_cast<double>(v.size()),
                1000.0 * static_cast<double>(v.size()) / sum,
                pct(0.5),
                pct(0.99),
                pct(0.999),
                v.back(),
                s.window_spikes,
                s.window_present_ms,
                describe(s.window_created));
            if (registry().config<Tag>().buffer_details.get()) {
                frame_stats::buffers::summary(1000.0 / qpc_freq());
            }
            s.window_start = now;
            s.window_ms.clear();
            s.window_present_ms  = 0.0;
            s.window_spikes      = 0;
            s.window_spike_lines = 0;
            s.window_created     = {};
        }
    } // namespace

    namespace frame_stats {
        void attach_device(ID3D11Device *dev) {
#ifdef WD_DXR_LAB
            if (dev && !registry().enabled<Tag>()) {
                const std::scoped_lock lock(g_hook_mutex);
                patch<CreateLayout>(dev, 11);
                patch<CreateShader<VS>>(dev, 12);
                patch<CreateShader<PS>>(dev, 15);
                return;
            }
#endif
            if (dev == nullptr || !registry().enabled<Tag>()) {
                return;
            }
            const std::scoped_lock lock(g_hook_mutex);
            if (g_attached.exchange(true)) {
                return;
            }
            patch<CreateBuffer>(dev, 3);
            patch<CreateTexture2D>(dev, 5);
            patch<CreateSRV>(dev, 7);
            patch<CreateLayout>(dev, 11);
            patch<CreateShader<VS>>(dev, 12);
            patch<CreateShader<GS>>(dev, 13);
            patch<CreateShader<PS>>(dev, 15);
            patch<CreateShader<HS>>(dev, 16);
            patch<CreateShader<DS>>(dev, 17);
            patch<CreateShader<CS>>(dev, 18);
            log::get()->info("FrameStats: device creation calls hooked");
        }

        void present_begin() {
            if (!g_attached.load(std::memory_order_relaxed)) {
                return;
            }
            auto &s = g_state;
            if (!registry().enabled<Tag>()) {
                if (s.last_begin != 0) {
                    s = {};
                    take(g_frame);
                }
                return;
            }
            const std::int64_t now = qpc();
            g_present_tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
            sampler::set_present_thread(GetCurrentThreadId());
            const Snapshot created = take(g_frame);
            if (s.last_begin == 0) {
                s.last_begin   = now;
                s.window_start = now;
                s.begin_ticks  = now;
                return;
            }
            const std::int64_t prev = s.last_begin;
            const double       ms   = to_ms(now - prev);
            s.last_begin            = now;
            s.begin_ticks           = now;
            const double med        = median_ms();

            const auto &cfg   = registry().config<Tag>();
            const bool  spike = s.recent_n >= 30 &&
                                ms >= static_cast<double>(cfg.spike_min_ms.get()) &&
                                ms >= med * static_cast<double>(cfg.spike_factor.get());
            if (spike) {
                ++s.window_spikes;
                if (s.window_spike_lines < spike_lines_per_window) {
                    ++s.window_spike_lines;
                    log::get()->info(
                        "FrameStats: spike {:.1f} ms (median {:.2f}), previous Present blocked {:.2f} ms; "
                        "created {}",
                        ms,
                        med,
                        to_ms(s.present_ticks),
                        describe(created));
                    sampler::queue(prev, now, ms, true);
                }
            }

            s.recent.at(s.recent_i) = ms;
            s.recent_i              = (s.recent_i + 1) % median_window;
            s.recent_n              = std::min(s.recent_n + 1, median_window);
            s.window_ms.push_back(ms);
            s.window_created.add(created);

            const int every = cfg.summary_seconds.get();
            if (every > 0 && to_ms(now - s.window_start) >= every * 1000.0) {
                sampler::queue(s.window_start, now, to_ms(now - s.window_start), false);
                summary(now);
            }
        }

        void present_end() {
            if (!g_attached.load(std::memory_order_relaxed) || !registry().enabled<Tag>() ||
                g_state.begin_ticks == 0) {
                return;
            }
            g_state.present_ticks = qpc() - g_state.begin_ticks;
            g_state.window_present_ms += to_ms(g_state.present_ticks);
        }
    } // namespace frame_stats

    auto HookTraits<Tag>::install(const Addrs & /*addrs*/) -> bool {
        const auto &cfg = registry().config<Tag>();
        log::get()->info(
            "FrameStats: on (spike = {:.1f}x median and >= {:.0f} ms, summary every {} s); "
            "needs Flip Model for Present timing",
            cfg.spike_factor.get(),
            cfg.spike_min_ms.get(),
            cfg.summary_seconds.get());
        if (cfg.sampler.get()) {
            frame_stats::sampler::start(cfg.sampler_top_n.get());
            log::get()->info("FrameStats: sampler on (all threads, ~1 ms)");
        }
        return true;
    }
} // namespace hooks
