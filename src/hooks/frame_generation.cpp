#include "hooks/frame_generation.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <d3d11.h>
#include <format>
#include <mutex>
#include <string>
#include <vector>
#include <wrl/client.h>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp" // IWYU pragma: keep

#include "early/early.hpp"
#include "hooks/hooks.hpp"
#include "hooks/proxy_present.hpp"
#include "hooks/antilag.hpp"
#include "hooks/streamline_fg.hpp"
#include "hooks/xess_fg.hpp"
#include "mem/inline_hook.hpp"

namespace hooks {
    namespace {
        using Tag = game::FrameGenerationHook;
        using Microsoft::WRL::ComPtr;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
#pragma clang diagnostic ignored "-Wglobal-constructors"
        safetyhook::InlineHook g_kick;
        safetyhook::InlineHook g_pass;

        // The frame's render passes, for HudDump.
        std::mutex               g_pass_mutex;
        std::vector<std::string> g_passes;
#pragma clang diagnostic pop

        std::atomic<bool> g_in_menu {false};
        thread_local bool g_hud_pass = false;

        // The main loop's object is also the pause manager (sub_7FFBFD63D550):
        // +40h how many things ask for a pause, +68h paused, +6Ah requests are
        // ignored. Online sessions keep running, but menus still ask.
        void update_menu(const std::byte *engine) {
            const auto requests = *reinterpret_cast<const std::uint32_t *>(engine + 0x40);
            const bool paused   = engine[0x68] != std::byte {0};
            const bool ignored  = engine[0x6A] != std::byte {0};
            const bool menu     = paused || (requests != 0 && !ignored);
            if (g_in_menu.exchange(menu) != menu) {
                log::get()->info("FrameGeneration: menu {} (paused {}, {} requests)",
                                 menu ? "open" : "closed",
                                 paused,
                                 requests);
            }
        }

        auto now_ms() -> double {
            LARGE_INTEGER t {};
            LARGE_INTEGER f {};
            QueryPerformanceCounter(&t);
            QueryPerformanceFrequency(&f);
            return static_cast<double>(t.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
        }

        // Holds the calling (main) thread to an even rhythm. A late frame starts
        // a new rhythm instead of being caught up on: bunched frames would push
        // the doubled output into V-Sync.
        void hold_to(float fps) {
            static double next = 0.0;
            if (!(fps > 1.0F)) {
                next = 0.0;
                return;
            }
            const double t0     = now_ms();
            const double period = 1000.0 / static_cast<double>(fps);
            if (t0 >= next) {
                next = t0 + period;
                return;
            }
            static HANDLE timer = CreateWaitableTimerExW(nullptr,
                                                         nullptr,
                                                         CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                         TIMER_ALL_ACCESS);
            const double  left  = std::min(next - t0, period);
            const double  end   = t0 + left;
            if (timer != nullptr && left > 1.5) {
                LARGE_INTEGER due {};
                due.QuadPart = -static_cast<LONGLONG>((left - 1.0) * 10000.0);
                if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) != FALSE) {
                    WaitForSingleObject(timer, 100);
                }
            }
            while (now_ms() < end) {
                YieldProcessor();
            }
            next = end + period;
        }

        // Main loop (sub_7FFBFE2236A0): hands the frame simulated last to the
        // renderer (sub_7FFBFD638750), then simulates the next one while that
        // renders. Sleeping right after the hand-over delays neither the
        // previous frame's rendering nor the next one's input.
        auto detour_kick(std::byte *engine) -> std::uintptr_t {
            update_menu(engine);
            const bool fsr = early::flip_model_state().frame_generation ==
                             early::FrameGeneration::fsr;
            // Whichever provider owns the swap chain; the other is inactive.
            streamline_fg::before_kick();
            xess_fg::before_kick();
            const auto result     = g_kick.unsafe_call<std::uintptr_t>(engine);
            const bool dlss_generating = streamline_fg::after_kick();
            const float cap = registry().config<Tag>().base_fps_cap.get();
            hold_to(fsr ? proxy_present::fsr_base_cap(cap) : (dlss_generating ? cap : 0.0F));
            if (fsr)
                antilag::before_input();
            xess_fg::after_kick(); // XeLL also paces the frames
            return result;
        }

        void record_pass(ID3D11DeviceContext    *ctx,
                         ID3D11RenderTargetView *rtv,
                         unsigned                flags,
                         bool                    backbuffer) {
            D3D11_TEXTURE2D_DESC          d {};
            D3D11_RENDER_TARGET_VIEW_DESC v {};
            ComPtr<ID3D11Resource>        res;
            ComPtr<ID3D11Texture2D>       tex;
            rtv->GetDesc(&v);
            rtv->GetResource(&res);
            if (SUCCEEDED(res.As(&tex))) {
                tex->GetDesc(&d);
            }
            const std::scoped_lock lock(g_pass_mutex);
            if (g_passes.size() < 400) {
                g_passes.push_back(std::format(
                    "{}{}x{} format {} view {} x{} at {} flags {:X}{}",
                    backbuffer ? "[BACK BUFFER] " : "",
                    d.Width,
                    d.Height,
                    static_cast<int>(d.Format),
                    static_cast<int>(v.Format),
                    d.SampleDesc.Count,
                    static_cast<const void *>(res.Get()),
                    flags,
                    ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED ? " deferred" : ""));
            }
        }

        // Binds a pass's render targets (sub_7FFBFDF1CBF0): +10h the D3D11
        // context, +3Ch clear flags, +78h the first colour target's handle
        // (+10h a view, else the texture object's view at +38h).
        auto detour_pass(std::byte *pass) -> std::uintptr_t {
            if (proxy_present::wants_inputs()) {
                // FireUi preserves the post-effect colour and clears only depth.
                // SMAA's earlier full-size targets also bind depth but use 0x1x flags.
                g_hud_pass = *reinterpret_cast<unsigned *>(pass + 0x3C) == 2;
                auto *ctx    = *reinterpret_cast<ID3D11DeviceContext **>(pass + 0x10);
                auto *handle = *reinterpret_cast<std::byte ***>(pass + 0x78);
                if (ctx != nullptr && handle != nullptr) {
                    auto *rtv = reinterpret_cast<ID3D11RenderTargetView *>(handle[2]); // NOLINT
                    if (rtv == nullptr && handle[0] != nullptr) {                      // NOLINT
                        rtv = *reinterpret_cast<ID3D11RenderTargetView **>(handle[0] + 0x38);
                    }
                    if (rtv != nullptr) {
                        const bool bb = proxy_present::target_bound(ctx, rtv);
                        if (proxy_present::dumping()) {
                            record_pass(ctx, rtv, *reinterpret_cast<unsigned *>(pass + 0x3C), bb);
                        }
                    }
                }
            }
            return g_pass.unsafe_call<std::uintptr_t>(pass);
        }
    } // namespace

    namespace frame_generation {
        auto in_hud_pass() -> bool {
            return g_hud_pass;
        }

        void frame_presented(bool log_passes) {
            HookTraits<game::DlaaHook>::end_native_capture();
            if (!log_passes) {
                return;
            }
            const std::scoped_lock lock(g_pass_mutex);
            std::string            text;
            for (const auto &p : g_passes) {
                text += "\n    " + p;
            }
            log::get()->info("FrameGen: {} passes:{}", g_passes.size(), text);
            g_passes.clear();
        }

        auto in_menu() -> bool {
            return g_in_menu.load(std::memory_order_relaxed);
        }
    } // namespace frame_generation

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        if (!early::flip_model_state().configured) {
            log::get()->error("FrameGeneration: needs [Flip Model] Enabled=true");
            return false;
        }
        const auto   call = *addrs.frame_kick_call;
        std::int32_t rel  = 0;
        std::memcpy(&rel, reinterpret_cast<const void *>(call + 1), sizeof(rel));
        const auto target = call + 5 + static_cast<std::uintptr_t>(static_cast<std::intptr_t>(rel));
        if (!mem::arm_inline(g_kick,
                             reinterpret_cast<void *>(target),
                             reinterpret_cast<void *>(&detour_kick))) {
            log::get()->error("FrameGeneration: failed to hook the main loop");
            return false;
        }
        if (addrs.pass_begin.has_value() &&
            !mem::arm_inline(g_pass,
                             reinterpret_cast<void *>(*addrs.pass_begin),
                             reinterpret_cast<void *>(&detour_pass))) {
            log::get()->warn("FrameGeneration: failed to hook render passes; no HUD-less picture");
        }
        // Share depth and motion capture even when no upscaler is selected.
        if (!registry().installed<game::DlaaHook>()) {
            log::get()->error("FrameGeneration: no depth or motion capture available");
            return false;
        }
        if (early::flip_model_state().frame_generation == early::FrameGeneration::dlss)
            log::get()->info("FrameGeneration: Reflex runs at frame start");
        return true;
    }
} // namespace hooks
