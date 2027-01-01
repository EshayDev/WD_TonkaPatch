#include "hooks/flip_model.hpp"

#include <cstdint>
#include <cstring>

#include <algorithm>
#include <array>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <intrin.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <wrl/client.h>

#include <Windows.h>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp" // IWYU pragma: keep

#include "early/early.hpp"
#include "hooks/borderless.hpp"
#include "hooks/frame_stats.hpp"
#include "hooks/hooks.hpp"
#include "hooks/proxy_present.hpp"

// Port of RogueFlip (a dxgi.dll proxy for AC Rogue) to an in-process hook.
//
// The methods hooked here belong to dxgi.dll's and d3d11.dll's classes, found
// through their vtables; hooking the function once covers every object of that
// class, including the factory the game creates itself. A temporary factory provides the factory
// vtable at install time; the swap chain and device vtables are patched when
// the game's swap chain is created.
//
// The swap chain is rewritten to FLIP_DISCARD with at least two buffers, no
// MSAA, no GDI_COMPATIBLE, a flip-compatible format and ALLOW_TEARING. If the
// changed swap chain cannot be created, the game's original one is.

namespace hooks {
    namespace {
        using Tag = game::FlipModelHook;
        using Microsoft::WRL::ComPtr;

        // vtable slots
        constexpr std::size_t kFactoryCreateSwapChain       = 10;
        constexpr std::size_t kFactory2CreateSwapChainHwnd  = 15;
        constexpr std::size_t kSwapChainPresent             = 8;
        constexpr std::size_t kSwapChainGetBuffer           = 9;
        constexpr std::size_t kSwapChainGetDesc             = 12;
        constexpr std::size_t kSwapChainResizeBuffers       = 13;
        constexpr std::size_t kSwapChain1Present1           = 22;
        constexpr std::size_t kDeviceCreateRenderTargetView = 9;

        using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE *)(IDXGIFactory *,
                                                               IUnknown *,
                                                               DXGI_SWAP_CHAIN_DESC *,
                                                               IDXGISwapChain **);
        using CreateSwapChainForHwndFn =
            HRESULT(STDMETHODCALLTYPE *)(IDXGIFactory2 *,
                                         IUnknown *,
                                         HWND,
                                         const DXGI_SWAP_CHAIN_DESC1 *,
                                         const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *,
                                         IDXGIOutput *,
                                         IDXGISwapChain1 **);
        using PresentFn   = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
        using Present1Fn  = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain1 *,
                                                         UINT,
                                                         UINT,
                                                         const DXGI_PRESENT_PARAMETERS *);
        using GetBufferFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, REFIID, void **);
        using GetDescFn   = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, DXGI_SWAP_CHAIN_DESC *);
        using ResizeBuffersFn =
            HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT, UINT, DXGI_FORMAT, UINT);
        using CreateRtvFn = HRESULT(STDMETHODCALLTYPE *)(ID3D11Device *,
                                                         ID3D11Resource *,
                                                         const D3D11_RENDER_TARGET_VIEW_DESC *,
                                                         ID3D11RenderTargetView **);

        CreateSwapChainFn        g_create_swap_chain      = nullptr;
        CreateSwapChainForHwndFn g_create_swap_chain_hwnd = nullptr;
        PresentFn                g_present                = nullptr;
        Present1Fn               g_present1               = nullptr;
        GetBufferFn              g_get_buffer             = nullptr;
        GetDescFn                g_get_desc               = nullptr;
        ResizeBuffersFn          g_resize_buffers         = nullptr;
        CreateRtvFn              g_create_rtv             = nullptr;

        struct ChainState {
            bool                    forced      = false; // turned into flip model by us
            bool                    tearing     = false; // created with ALLOW_TEARING
            bool                    srgb        = false; // back buffer format lost its _SRGB
            DXGI_FORMAT             srgb_format = DXGI_FORMAT_UNKNOWN;
            ID3D11DeviceContext    *ctx         = nullptr; // immediate context, not owned
            std::vector<IUnknown *> buffers;               // back buffer identities, not owned
            std::uint64_t           presents      = 0;
            std::uint64_t           tear_presents = 0;
            ULONGLONG               first_tick    = 0;
            bool                    summarized    = false;
            // What the game asked for, reported back by GetDesc: the game
            // rebuilds its swap chain from GetDesc on a resolution change, and
            // must ask for its own format (sRGB) and window again.
            bool                 has_game_desc = false;
            DXGI_SWAP_EFFECT     game_effect   = DXGI_SWAP_EFFECT_DISCARD;
            UINT                 game_buffers  = 1;
            DXGI_FORMAT          game_format   = DXGI_FORMAT_UNKNOWN;
            UINT                 game_flags    = 0;
            HWND                 game_window   = nullptr;
        };

        void set_game_desc(ChainState       &st,
                           DXGI_SWAP_EFFECT  effect,
                           UINT              buffers,
                           DXGI_FORMAT       format,
                           UINT              flags,
                           HWND              window) {
            st.has_game_desc = true;
            st.game_effect   = effect;
            st.game_buffers  = buffers;
            st.game_format   = format;
            st.game_flags    = flags;
            st.game_window   = window;
        }

        std::mutex                             g_mutex;
        std::unordered_map<void *, ChainState> g_chains;
        bool                                   g_tearing_supported = false;
        early::FlipModelSettings               g_settings;
        thread_local int                       t_in_create = 0;

        auto identity(IUnknown *p) -> void * {
            IUnknown *id = nullptr;
            if (p != nullptr && SUCCEEDED(p->QueryInterface(IID_PPV_ARGS(&id)))) {
                id->Release();
            }
            return id;
        }

        auto effect_name(DXGI_SWAP_EFFECT e) -> const char * {
            switch (e) {
                case DXGI_SWAP_EFFECT_DISCARD:
                    return "DISCARD (blt)";
                case DXGI_SWAP_EFFECT_SEQUENTIAL:
                    return "SEQUENTIAL (blt)";
                case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL:
                    return "FLIP_SEQUENTIAL";
                case DXGI_SWAP_EFFECT_FLIP_DISCARD:
                    return "FLIP_DISCARD";
                default:
                    return "?";
            }
        }

        auto is_flip(DXGI_SWAP_EFFECT e) -> bool {
            return e == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL || e == DXGI_SWAP_EFFECT_FLIP_DISCARD;
        }

        // Formats flip model accepts. sRGB moves from the buffer into the view.
        auto flip_format(DXGI_FORMAT f, DXGI_FORMAT &srgb_view) -> DXGI_FORMAT {
            srgb_view = DXGI_FORMAT_UNKNOWN;
            switch (f) {
                case DXGI_FORMAT_R16G16B16A16_FLOAT:
                case DXGI_FORMAT_B8G8R8A8_UNORM:
                case DXGI_FORMAT_R8G8B8A8_UNORM:
                case DXGI_FORMAT_R10G10B10A2_UNORM:
                case DXGI_FORMAT_UNKNOWN:
                    return f;
                case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                    srgb_view = f;
                    return DXGI_FORMAT_R8G8B8A8_UNORM;
                case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
                    srgb_view = f;
                    return DXGI_FORMAT_B8G8R8A8_UNORM;
                case DXGI_FORMAT_B8G8R8X8_UNORM:
                    return DXGI_FORMAT_B8G8R8A8_UNORM;
                case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
                    srgb_view = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
                    return DXGI_FORMAT_B8G8R8A8_UNORM;
                default:
                    return DXGI_FORMAT_R8G8B8A8_UNORM;
            }
        }

        // Inline-hooks the function a class vtable slot points at. The vtable is
        // left alone, so it still points into dxgi.dll / d3d11.dll; overlays such
        // as RTSS find Present through a vtable of their own and refuse, or
        // misfire on, a slot that leads into another module. They hook on top of
        // an inline hook without trouble, as they do with Steam's and Discord's.
        std::mutex                          g_hook_mutex;
        std::vector<safetyhook::InlineHook> g_inline_hooks;

        template<typename Fn>
        auto patch_slot(void *object, std::size_t slot, Fn hook, Fn &orig, const char *what)
            -> bool {
            auto                 **vtbl   = *static_cast<void ***>(object);
            void *const            target = vtbl[slot]; // NOLINT
            const std::scoped_lock lock(g_hook_mutex);
            if (orig != nullptr) {
                return true; // shared class, already hooked
            }
            if (target == reinterpret_cast<void *>(hook)) { // NOLINT
                return true;
            }
            // Disarmed until `orig` is set: the detour calls through it.
            auto result = safetyhook::InlineHook::create(target,
                                                         reinterpret_cast<void *>(hook), // NOLINT
                                                         safetyhook::InlineHook::StartDisabled);
            if (!result) {
                log::get()->error("FlipModel: failed to hook {} at {}", what, target);
                return false;
            }
            orig = result->original<Fn>();
            g_inline_hooks.push_back(std::move(*result));
            if (!g_inline_hooks.back().enable()) {
                g_inline_hooks.pop_back();
                orig = nullptr;
                log::get()->error("FlipModel: failed to enable the {} hook", what);
                return false;
            }
            log::get()->debug("FlipModel: hooked {} (vtable {} slot {} -> {})",
                              what,
                              static_cast<void *>(vtbl),
                              slot,
                              target);
            return true;
        }

        struct DescRefs {
            DXGI_SWAP_EFFECT &effect;
            UINT             &buffers;
            DXGI_FORMAT      &format;
            DXGI_SAMPLE_DESC &sample;
            UINT             &flags;
        };

        auto modify(const DescRefs &d) -> ChainState {
            const auto &cfg = g_settings;
            ChainState  st;
            if (!is_flip(d.effect)) {
                d.effect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                st.forced = true;
            }
            const int want = cfg.buffer_count;
            d.buffers      = std::clamp(want > 0 ? static_cast<UINT>(want) : d.buffers, 2U, 16U);

            DXGI_FORMAT srgb = DXGI_FORMAT_UNKNOWN;
            d.format         = flip_format(d.format, srgb);
            if (srgb != DXGI_FORMAT_UNKNOWN) {
                st.srgb        = true;
                st.srgb_format = srgb;
            }
            if (d.sample.Count > 1) {
                log::get()->warn("FlipModel: back buffer had MSAA x{}, removing it",
                                 d.sample.Count);
            }
            d.sample = {1, 0};
            d.flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE);
            if (cfg.allow_tearing && g_tearing_supported) {
                d.flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
                st.tearing = true;
            }
            return st;
        }

        void hook_swap_chain(IUnknown *sc);
        void hook_device(ID3D11Device *dev);

        void register_chain(IUnknown *sc, IUnknown *device, ChainState st) {
            ComPtr<ID3D11Device> d3d;
            if (device != nullptr && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d3d)))) {
                ComPtr<ID3D11DeviceContext> ctx;
                d3d->GetImmediateContext(&ctx);
                st.ctx = ctx.Get(); // lives as long as the device
                if (st.srgb) {
                    hook_device(d3d.Get());
                }
            }
            {
                const std::scoped_lock lock(g_mutex);
                g_chains[identity(sc)] = st;
            }
            hook_swap_chain(sc);

            ComPtr<IDXGISwapChain> chain;
            DXGI_SWAP_CHAIN_DESC   d {};
            if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&chain))) &&
                SUCCEEDED(g_get_desc != nullptr ? g_get_desc(chain.Get(), &d)
                                                : chain->GetDesc(&d))) {
                log::get()->info(
                    "FlipModel: swap chain is now {}, {} buffers, {}x{} format {}, windowed {}, flags 0x{:X}",
                    effect_name(d.SwapEffect),
                    d.BufferCount,
                    d.BufferDesc.Width,
                    d.BufferDesc.Height,
                    static_cast<int>(d.BufferDesc.Format),
                    d.Windowed,
                    d.Flags);
            }
        }

        void hide_present(IUnknown *chain);

        auto STDMETHODCALLTYPE hook_create_swap_chain(IDXGIFactory         *f,
                                                      IUnknown             *dev,
                                                      DXGI_SWAP_CHAIN_DESC *desc,
                                                      IDXGISwapChain      **out) -> HRESULT {
            if (t_in_create != 0 || desc == nullptr || out == nullptr) {
                return g_create_swap_chain(f, dev, desc, out);
            }
            if (!g_settings.enabled) {
                const auto hr = g_create_swap_chain(f, dev, desc, out);
                if (SUCCEEDED(hr) && *out)
                    hook_swap_chain(*out);
                return hr;
            }
            ++t_in_create;
            log::get()->info(
                "FlipModel: game asked for {}, {} buffers, {}x{} format {}, MSAA {}, windowed {}, flags 0x{:X}",
                effect_name(desc->SwapEffect),
                desc->BufferCount,
                desc->BufferDesc.Width,
                desc->BufferDesc.Height,
                static_cast<int>(desc->BufferDesc.Format),
                desc->SampleDesc.Count,
                desc->Windowed,
                desc->Flags);
            // Rebuilt from GetDesc of a proxied chain: back to the real window.
            DXGI_SWAP_CHAIN_DESC orig = *desc;
            orig.OutputWindow         = proxy_present::real_window(orig.OutputWindow);
            desc                      = &orig;
            DXGI_SWAP_CHAIN_DESC d    = orig;
            ChainState           st =
                modify({d.SwapEffect, d.BufferCount, d.BufferDesc.Format, d.SampleDesc, d.Flags});
            HWND hidden = nullptr;
            if (d.Windowed != FALSE) {
                hidden = proxy_present::create(dev,
                                               d.OutputWindow,
                                               d.BufferDesc.Width,
                                               d.BufferDesc.Height,
                                               d.BufferDesc.Format,
                                               st.tearing);
                if (hidden != nullptr) {
                    d.OutputWindow = hidden;
                }
            }
            HRESULT hr = g_create_swap_chain(f, dev, &d, out);
            if (FAILED(hr) && hidden != nullptr) {
                proxy_present::cancel();
                hidden = nullptr;
            }
            if (FAILED(hr)) {
                log::get()->warn(
                    "FlipModel: flip-model swap chain failed (0x{:08X}), using the game's original",
                    static_cast<std::uint32_t>(hr));
                st = ChainState {};
                hr = g_create_swap_chain(f, dev, desc, out);
            }
            ++early::flip_model_state().chains_created;
            if (st.forced) {
                ++early::flip_model_state().chains_forced;
            }
            if (SUCCEEDED(hr) && *out != nullptr) {
                if (st.forced || hidden != nullptr) {
                    set_game_desc(st,
                                  desc->SwapEffect,
                                  desc->BufferCount,
                                  desc->BufferDesc.Format,
                                  desc->Flags,
                                  desc->OutputWindow);
                }
                register_chain(*out, dev, st);
                if (hidden != nullptr) {
                    proxy_present::attach(*out);
                    hide_present(*out);
                }
            }
            --t_in_create;
            return hr;
        }

        auto STDMETHODCALLTYPE hook_create_swap_chain_hwnd(IDXGIFactory2               *f,
                                                           IUnknown                    *dev,
                                                           HWND                         hwnd,
                                                           const DXGI_SWAP_CHAIN_DESC1 *desc,
                                                           const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs,
                                                           IDXGIOutput      *output,
                                                           IDXGISwapChain1 **out) -> HRESULT {
            if (t_in_create != 0 || desc == nullptr || out == nullptr) {
                return g_create_swap_chain_hwnd(f, dev, hwnd, desc, fs, output, out);
            }
            if (!g_settings.enabled) {
                const auto hr = g_create_swap_chain_hwnd(f, dev, hwnd, desc, fs, output, out);
                if (SUCCEEDED(hr) && *out)
                    hook_swap_chain(*out);
                return hr;
            }
            ++t_in_create;
            log::get()->info(
                "FlipModel: game asked (ForHwnd) for {}, {} buffers, {}x{} format {}, flags 0x{:X}",
                effect_name(desc->SwapEffect),
                desc->BufferCount,
                desc->Width,
                desc->Height,
                static_cast<int>(desc->Format),
                desc->Flags);
            hwnd                    = proxy_present::real_window(hwnd);
            DXGI_SWAP_CHAIN_DESC1 d = *desc;
            ChainState st = modify({d.SwapEffect, d.BufferCount, d.Format, d.SampleDesc, d.Flags});
            HWND       target = hwnd;
            HWND       hidden = nullptr;
            if (fs == nullptr || fs->Windowed != FALSE) {
                hidden = proxy_present::create(dev, hwnd, d.Width, d.Height, d.Format, st.tearing);
                if (hidden != nullptr) {
                    target = hidden;
                }
            }
            HRESULT hr = g_create_swap_chain_hwnd(f, dev, target, &d, fs, output, out);
            if (FAILED(hr) && hidden != nullptr) {
                proxy_present::cancel();
                hidden = nullptr;
            }
            if (FAILED(hr)) {
                log::get()->warn(
                    "FlipModel: flip-model swap chain failed (0x{:08X}), using the game's original",
                    static_cast<std::uint32_t>(hr));
                st = ChainState {};
                hr = g_create_swap_chain_hwnd(f, dev, hwnd, desc, fs, output, out);
            }
            ++early::flip_model_state().chains_created;
            if (st.forced) {
                ++early::flip_model_state().chains_forced;
            }
            if (SUCCEEDED(hr) && *out != nullptr) {
                if (st.forced || hidden != nullptr) {
                    set_game_desc(st, desc->SwapEffect, desc->BufferCount, desc->Format, desc->Flags, hwnd);
                }
                register_chain(*out, dev, st);
                if (hidden != nullptr) {
                    proxy_present::attach(*out);
                    hide_present(*out);
                }
            }
            --t_in_create;
            return hr;
        }

        struct PresentInfo {
            bool                 known   = false;
            bool                 forced  = false;
            bool                 tearing = false;
            ID3D11DeviceContext *ctx     = nullptr;
        };

        auto present_info(IUnknown *sc) -> PresentInfo {
            const std::scoped_lock lock(g_mutex);
            const auto             it = g_chains.find(identity(sc));
            if (it == g_chains.end()) {
                return {};
            }
            return {true, it->second.forced, it->second.tearing, it->second.ctx};
        }

        void count_present(IDXGISwapChain *sc, bool tore) {
            bool          summary = false;
            std::uint64_t n = 0, nt = 0;
            ULONGLONG     ms = 0;
            {
                const std::scoped_lock lock(g_mutex);
                const auto             it = g_chains.find(identity(sc));
                if (it == g_chains.end()) {
                    return;
                }
                auto           &s   = it->second;
                const ULONGLONG now = GetTickCount64();
                if (s.presents == 0) {
                    s.first_tick = now;
                }
                ++s.presents;
                if (tore) {
                    ++s.tear_presents;
                }
                if (!s.summarized && now - s.first_tick >= 15000) {
                    s.summarized = true;
                    summary      = true;
                    n            = s.presents;
                    nt           = s.tear_presents;
                    ms           = now - s.first_tick;
                }
            }
            if (summary) {
                DXGI_SWAP_CHAIN_DESC d {};
                if (g_get_desc != nullptr) {
                    g_get_desc(sc, &d);
                }
                BOOL fs = FALSE;
                sc->GetFullscreenState(&fs, nullptr);
                log::get()->info(
                    "FlipModel: first {} s: {} presents (~{:.0f} fps), {} with tearing; {}, {} buffers, exclusive fullscreen {}",
                    ms / 1000,
                    n,
                    static_cast<double>(n) * 1000.0 / static_cast<double>(ms),
                    nt,
                    effect_name(d.SwapEffect),
                    d.BufferCount,
                    fs);
            }
        }

        template<typename Call>
        auto do_present_inner(IDXGISwapChain *sc, UINT sync, UINT flags, Call &&call) -> HRESULT;

        constexpr GUID fitted_window {
            0x7839448c, 0x17bc, 0x4953, {0xb8, 0x4b, 0x5d, 0x37, 0xdf, 0x15, 0x86, 0xd8}};

        void fit_borderless(IDXGISwapChain *sc) {
            // WD can apply the window style and position after chain creation.
            // Recheck occasionally for mode changes, monitor moves and restores.
            static thread_local ULONGLONG next = 0;
            const auto now = GetTickCount64();
            if (now < next)
                return;
            next = now + 500;
            DXGI_SWAP_CHAIN_DESC d {};
            BOOL exclusive = FALSE;
            if (FAILED(sc->GetDesc(&d)) || !d.Windowed ||
                FAILED(sc->GetFullscreenState(&exclusive, nullptr)) || exclusive)
                return;
            // Our GetDesc reports the real game HWND even with frame generation.
            RECT before {}, target {};
            if (!borderless::bounds(d.OutputWindow, before, target))
                return;
            // WM_SIZE may synchronously trigger ResizeBuffers(0,0). Tag the
            // chain first, without holding our state lock across window calls.
            sc->SetPrivateData(fitted_window, sizeof(HWND), &d.OutputWindow);
            if (!borderless::expand(d.OutputWindow, target)) {
                sc->SetPrivateData(fitted_window, 0, nullptr);
                return;
            }
            log::get()->info("Borderless: window {}x{} -> {}x{} at {},{}; buffers {}x{}",
                             before.right - before.left, before.bottom - before.top,
                             target.right - target.left, target.bottom - target.top,
                             target.left, target.top, d.BufferDesc.Width, d.BufferDesc.Height);
        }

        template<typename Call>
        auto do_present(IDXGISwapChain *sc, UINT sync, UINT flags, Call &&call) -> HRESULT {
            if (proxy_present::bypass(sc)) {
                return call(sync, flags); // our D3D12 swap chain, or DLSS-G presenting on it
            }
            const bool test = (flags & DXGI_PRESENT_TEST) != 0;
            if (!test)
                fit_borderless(sc);
            if (!g_settings.enabled)
                return call(sync, flags);
            if (!test) {
                frame_stats::present_begin();
            }
            const HRESULT hr = do_present_inner(sc, sync, flags, std::forward<Call>(call));
            if (!test) {
                frame_stats::present_end();
            }
            return hr;
        }

        template<typename Call>
        auto do_present_inner(IDXGISwapChain *sc, UINT sync, UINT flags, Call &&call) -> HRESULT {
            const PresentInfo pi = present_info(sc);
            if (!pi.known) {
                return call(sync, flags);
            }
            bool tore = false;
            if (pi.tearing && sync == 0 && (flags & DXGI_PRESENT_TEST) == 0) {
                BOOL fs = FALSE;
                sc->GetFullscreenState(&fs, nullptr);
                if (fs == FALSE) {
                    flags |= DXGI_PRESENT_ALLOW_TEARING;
                    tore = true;
                }
            }
            if (!pi.tearing) {
                flags &= ~static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING);
            }

            std::array<ID3D11RenderTargetView *, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> rtv {};
            ID3D11DepthStencilView *dsv  = nullptr;
            UINT                    nrtv = 0;
            const bool rebind = pi.forced && pi.ctx != nullptr &&
                                (flags & DXGI_PRESENT_TEST) == 0 && g_settings.rebind_targets;
            if (rebind) {
                pi.ctx->OMGetRenderTargets(static_cast<UINT>(rtv.size()), rtv.data(), &dsv);
                for (UINT i = 0; i < rtv.size(); ++i) {
                    if (rtv.at(i) != nullptr) {
                        nrtv = i + 1;
                    }
                }
            }

            HRESULT hr = S_OK;
            // Recreating the output swap chain during a provider change must
            // not re-enter the game's factory hooks.
            ++t_in_create;
            const bool handled = proxy_present::present(sc, sync, flags, hr);
            --t_in_create;
            if (!handled) {
                hr = call(sync, flags);
            }

            if (rebind) {
                if (nrtv != 0 || dsv != nullptr) {
                    pi.ctx->OMSetRenderTargets(nrtv, rtv.data(), dsv);
                }
                for (auto *v : rtv) {
                    if (v != nullptr) {
                        v->Release();
                    }
                }
                if (dsv != nullptr) {
                    dsv->Release();
                }
            }
            if (SUCCEEDED(hr)) {
                count_present(sc, tore);
            }
            return hr;
        }

        auto STDMETHODCALLTYPE hook_present(IDXGISwapChain *sc, UINT sync, UINT flags) -> HRESULT {
            return do_present(sc, sync, flags, [&](UINT s, UINT f) { return g_present(sc, s, f); });
        }

        auto STDMETHODCALLTYPE hook_present1(IDXGISwapChain1               *sc,
                                             UINT                           sync,
                                             UINT                           flags,
                                             const DXGI_PRESENT_PARAMETERS *params) -> HRESULT {
            return do_present(sc, sync, flags, [&](UINT s, UINT f) {
                return g_present1(sc, s, f, params);
            });
        }

        // dxgi.dll's own Present of the game's swap chain class, hooks and all.
        PresentFn  g_dxgi_present  = nullptr;
        Present1Fn g_dxgi_present1 = nullptr;

        auto STDMETHODCALLTYPE hidden_present(IDXGISwapChain *sc, UINT sync, UINT flags)
            -> HRESULT {
            if (!proxy_present::owns(sc)) {
                return g_dxgi_present(sc, sync, flags);
            }
            return do_present(sc, sync, flags, [&](UINT s, UINT f) { return g_present(sc, s, f); });
        }

        auto STDMETHODCALLTYPE hidden_present1(IDXGISwapChain1               *sc,
                                               UINT                           sync,
                                               UINT                           flags,
                                               const DXGI_PRESENT_PARAMETERS *params) -> HRESULT {
            if (!proxy_present::owns(sc)) {
                return g_dxgi_present1(sc, sync, flags, params);
            }
            return do_present(sc, sync, flags, [&](UINT s, UINT f) {
                return g_present1(sc, s, f, params);
            });
        }

        // Presenting through D3D12: the game's Present on its own swap chain
        // must not go through dxgi.dll, where overlays have hooked it. RTSS would
        // draw on both swap chains, and rebuild its renderer (a D3D11On12 device,
        // 40 ms inside our Present, its overlay flickering) whenever it went from
        // the D3D11 one back to the D3D12 one. So this one object gets a vtable of
        // its own; the class's, which overlays look at, is left alone.
        // Nor may it call hook_present: RTSS follows the jump out of dxgi.dll and
        // patches hook_present itself.
        void hide_present(IUnknown *chain) {
            ComPtr<IDXGISwapChain1> sc;
            if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&sc)))) {
                return;
            }
            constexpr std::size_t kSlots = 64; // IDXGISwapChain4 has 41
            void               ***object = reinterpret_cast<void ***>(sc.Get());
            void                **vtbl   = *object;
            if (vtbl[kSwapChainPresent] == reinterpret_cast<void *>(&hidden_present)) { // NOLINT
                return;
            }
            g_dxgi_present  = reinterpret_cast<PresentFn>(vtbl[kSwapChainPresent]);    // NOLINT
            g_dxgi_present1 = reinterpret_cast<Present1Fn>(vtbl[kSwapChain1Present1]); // NOLINT
            // Kept for the process. One slot ahead of the table: its RTTI.
            static std::array<void *, kSlots + 1> copy {};
            std::copy_n(vtbl - 1, copy.size(), copy.begin());
            copy.at(1 + kSwapChainPresent)   = reinterpret_cast<void *>(&hidden_present);
            copy.at(1 + kSwapChain1Present1) = reinterpret_cast<void *>(&hidden_present1);
            *object                          = copy.data() + 1;
        }

        auto STDMETHODCALLTYPE hook_get_buffer(IDXGISwapChain *sc,
                                               UINT            index,
                                               REFIID          riid,
                                               void          **out) -> HRESULT {
            const HRESULT hr = g_get_buffer(sc, index, riid, out);
            if (SUCCEEDED(hr) && out != nullptr && *out != nullptr) {
                void                  *id = identity(static_cast<IUnknown *>(*out));
                const std::scoped_lock lock(g_mutex);
                const auto             it = g_chains.find(identity(sc));
                if (it != g_chains.end() && it->second.srgb) {
                    auto &b = it->second.buffers;
                    if (std::ranges::find(b, id) == b.end()) {
                        b.push_back(static_cast<IUnknown *>(id));
                    }
                }
            }
            return hr;
        }

        auto STDMETHODCALLTYPE hook_get_desc(IDXGISwapChain *sc, DXGI_SWAP_CHAIN_DESC *desc)
            -> HRESULT {
            const HRESULT hr = g_get_desc(sc, desc);
            if (FAILED(hr) || desc == nullptr) {
                return hr;
            }
            const std::scoped_lock lock(g_mutex);
            const auto             it = g_chains.find(identity(sc));
            if (it != g_chains.end() && it->second.has_game_desc) {
                const auto &st   = it->second;
                desc->SwapEffect = st.game_effect;
                desc->BufferCount = st.game_buffers;
                if (st.game_format != DXGI_FORMAT_UNKNOWN) {
                    desc->BufferDesc.Format = st.game_format;
                }
                desc->Flags        = st.game_flags;
                desc->OutputWindow = st.game_window;
            }
            return hr;
        }

        auto STDMETHODCALLTYPE hook_resize_buffers(
            IDXGISwapChain *sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags)
            -> HRESULT {
            bool known = false, tearing = false;
            {
                const std::scoped_lock lock(g_mutex);
                const auto             it = g_chains.find(identity(sc));
                if (it != g_chains.end()) {
                    known   = it->second.forced;
                    tearing = it->second.tearing;
                    it->second.buffers.clear();
                    if (count != 0) {
                        it->second.game_buffers = count;
                    }
                    if (fmt != DXGI_FORMAT_UNKNOWN) {
                        it->second.game_format = fmt;
                    }
                    it->second.game_flags = flags;
                }
            }
            if (!w || !h) {
                HWND window = nullptr;
                UINT bytes = sizeof(window);
                DXGI_SWAP_CHAIN_DESC d {};
                if (SUCCEEDED(sc->GetPrivateData(fitted_window, &bytes, &window)) &&
                    borderless::eligible(window) && SUCCEEDED(sc->GetDesc(&d)) && d.Windowed) {
                    if (!w)
                        w = d.BufferDesc.Width;
                    if (!h)
                        h = d.BufferDesc.Height;
                }
            }
            if (!known) {
                return g_resize_buffers(sc, count, w, h, fmt, flags);
            }
            if (w == 0 || h == 0) {
                // The game's swap chain is on the hidden window when presenting
                // through D3D12: size it from the real one.
                proxy_present::resize_size(sc, w, h);
            }
            const int want = g_settings.buffer_count;
            UINT      c    = count;
            if (c != 0) {
                c = std::clamp(want > 0 ? static_cast<UINT>(want) : c, 2U, 16U);
            }
            DXGI_FORMAT       srgb = DXGI_FORMAT_UNKNOWN;
            const DXGI_FORMAT nf   = flip_format(fmt, srgb);
            UINT              f = flags & ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE);
            if (tearing) {
                f |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
            } else {
                f &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
            }
            const HRESULT hr = g_resize_buffers(sc, c, w, h, nf, f);
            log::get()->info(
                "FlipModel: ResizeBuffers({}, {}x{}, format {}, flags 0x{:X}) -> ({}, format {}, flags 0x{:X}) = 0x{:08X}",
                count,
                w,
                h,
                static_cast<int>(fmt),
                flags,
                c,
                static_cast<int>(nf),
                f,
                static_cast<std::uint32_t>(hr));
            if (SUCCEEDED(hr) && srgb != DXGI_FORMAT_UNKNOWN) {
                const std::scoped_lock lock(g_mutex);
                const auto             it = g_chains.find(identity(sc));
                if (it != g_chains.end()) {
                    it->second.srgb        = true;
                    it->second.srgb_format = srgb;
                }
            }
            return hr;
        }

        auto module_of(void *addr) -> HMODULE {
            HMODULE mod = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCWSTR>(addr),
                               &mod);
            return mod;
        }

        auto module_name(HMODULE mod) -> std::string {
            if (mod == nullptr) {
                return "?";
            }
            char path[MAX_PATH] {};
            GetModuleFileNameA(mod, path, MAX_PATH);
            const char *base = std::strrchr(path, '\\');
            return base != nullptr ? base + 1 : path;
        }

        // The game's renderer, as opposed to an overlay (RTSS, Ubisoft Connect,
        // Steam) drawing into the back buffer from its own Present hook.
        auto is_game_module(HMODULE mod) -> bool {
            return mod != nullptr && (mod == GetModuleHandleW(L"Disrupt_b64.dll") ||
                                      mod == GetModuleHandleW(nullptr));
        }

        // One log line per (caller module, decision) instead of one per frame.
        void log_rtv_once(HMODULE                              caller,
                          bool                                 restored,
                          const D3D11_RENDER_TARGET_VIEW_DESC *desc,
                          DXGI_FORMAT                          format,
                          HRESULT                              hr) {
            static std::mutex                         mutex;
            static std::unordered_set<std::uintptr_t> seen;
            const std::uintptr_t key = reinterpret_cast<std::uintptr_t>(caller) ^
                                       (restored ? 1U : 0U) ^ (desc != nullptr ? 2U : 0U);
            {
                const std::scoped_lock lock(mutex);
                if (!seen.insert(key).second) {
                    return;
                }
            }
            const int from = desc != nullptr ? static_cast<int>(desc->Format) : 0;
            if (restored) {
                log::get()->info(
                    "FlipModel: restoring back-buffer RTV sRGB for {} ({} -> {}, explicit {}, result 0x{:08X}); further views from it not logged",
                    module_name(caller),
                    from,
                    static_cast<int>(format),
                    desc != nullptr,
                    static_cast<std::uint32_t>(hr));
            } else {
                log::get()->info(
                    "FlipModel: leaving back-buffer RTV UNORM for overlay {} (format {}, explicit {}); further views from it not logged",
                    module_name(caller),
                    from,
                    desc != nullptr);
            }
        }

        // An sRGB back buffer became UNORM: keep the game's views of it sRGB.
        // Overlays get the UNORM view: they draw already gamma-encoded colours
        // and an sRGB view would encode them twice (washed out, grey blacks).
        auto STDMETHODCALLTYPE hook_create_rtv(ID3D11Device                        *dev,
                                               ID3D11Resource                      *res,
                                               const D3D11_RENDER_TARGET_VIEW_DESC *desc,
                                               ID3D11RenderTargetView **out) -> HRESULT {
            if (res == nullptr) {
                return g_create_rtv(dev, res, desc, out);
            }
            HMODULE     caller = module_of(_ReturnAddress());
            void       *id     = identity(res);
            DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
            {
                const std::scoped_lock lock(g_mutex);
                for (const auto &[key, st] : g_chains) {
                    if (st.srgb && std::ranges::find(st.buffers, id) != st.buffers.end()) {
                        format = st.srgb_format;
                        break;
                    }
                }
            }
            if (format == DXGI_FORMAT_UNKNOWN) {
                return g_create_rtv(dev, res, desc, out);
            }
            if (!is_game_module(caller)) {
                log_rtv_once(caller, false, desc, format, S_OK);
                return g_create_rtv(dev, res, desc, out);
            }
            // WD can construct an explicit view from the converted buffer's
            // UNORM descriptor. Restore the original sRGB write conversion
            // for that view too; retain its dimension/mip/slice fields.
            const DXGI_FORMAT unorm = format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                                          ? DXGI_FORMAT_R8G8B8A8_UNORM
                                          : DXGI_FORMAT_B8G8R8A8_UNORM;
            if (desc != nullptr && desc->Format != DXGI_FORMAT_UNKNOWN && desc->Format != unorm) {
                return g_create_rtv(dev, res, desc, out);
            }
            D3D11_RENDER_TARGET_VIEW_DESC d {};
            if (desc != nullptr) {
                d = *desc;
            } else {
                d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            }
            d.Format         = format;
            const HRESULT hr = g_create_rtv(dev, res, &d, out);
            log_rtv_once(caller, true, desc, format, hr);
            return hr;
        }

        void hook_swap_chain(IUnknown *obj) {
            ComPtr<IDXGISwapChain> sc;
            if (SUCCEEDED(obj->QueryInterface(IID_PPV_ARGS(&sc)))) {
                patch_slot(sc.Get(),
                           kSwapChainPresent,
                           &hook_present,
                           g_present,
                           "IDXGISwapChain::Present");
                patch_slot(sc.Get(),
                           kSwapChainGetBuffer,
                           &hook_get_buffer,
                           g_get_buffer,
                           "IDXGISwapChain::GetBuffer");
                patch_slot(sc.Get(),
                           kSwapChainGetDesc,
                           &hook_get_desc,
                           g_get_desc,
                           "IDXGISwapChain::GetDesc");
                patch_slot(sc.Get(),
                           kSwapChainResizeBuffers,
                           &hook_resize_buffers,
                           g_resize_buffers,
                           "IDXGISwapChain::ResizeBuffers");
            }
            ComPtr<IDXGISwapChain1> sc1;
            if (SUCCEEDED(obj->QueryInterface(IID_PPV_ARGS(&sc1)))) {
                patch_slot(sc1.Get(),
                           kSwapChain1Present1,
                           &hook_present1,
                           g_present1,
                           "IDXGISwapChain1::Present1");
            }
        }

        void hook_device(ID3D11Device *dev) {
            patch_slot(dev,
                       kDeviceCreateRenderTargetView,
                       &hook_create_rtv,
                       g_create_rtv,
                       "ID3D11Device::CreateRenderTargetView");
            frame_stats::attach_device(dev);
        }
    } // namespace

    namespace {
        // Patches the factory vtable through a factory of our own; the game's
        // factories share it.
        auto arm_dxgi(HMODULE dxgi) -> bool {
            using CreateFactory1Fn = HRESULT(WINAPI *)(REFIID, void **);
            const auto create_factory =
                reinterpret_cast<CreateFactory1Fn>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
            if (create_factory == nullptr) {
                return false;
            }
            ComPtr<IDXGIFactory1> factory;
            if (FAILED(create_factory(IID_PPV_ARGS(&factory)))) {
                return false;
            }
            ComPtr<IDXGIFactory5> factory5;
            if (SUCCEEDED(factory.As(&factory5))) {
                BOOL allow = FALSE;
                if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                                            &allow,
                                                            sizeof(allow)))) {
                    g_tearing_supported = allow != FALSE;
                }
            }
            if (!patch_slot(factory.Get(),
                            kFactoryCreateSwapChain,
                            &hook_create_swap_chain,
                            g_create_swap_chain,
                            "IDXGIFactory::CreateSwapChain")) {
                return false;
            }
            ComPtr<IDXGIFactory2> factory2;
            if (SUCCEEDED(factory.As(&factory2))) {
                patch_slot(factory2.Get(),
                           kFactory2CreateSwapChainHwnd,
                           &hook_create_swap_chain_hwnd,
                           g_create_swap_chain_hwnd,
                           "IDXGIFactory2::CreateSwapChainForHwnd");
            }
            return true;
        }

        DWORD WINAPI wait_for_dxgi(LPVOID /*unused*/) {
            // The game loads dxgi.dll while VMProtect unpacks, well before it
            // creates a window; poll for it rather than load it under DllMain.
            for (int i = 0; i < 120000; ++i) {
                if (HMODULE dxgi = GetModuleHandleW(L"dxgi.dll"); dxgi != nullptr) {
                    auto &st = early::flip_model_state();
                    st.tearing_supported.store(false);
                    const bool ok = arm_dxgi(dxgi);
                    st.tearing_supported.store(g_tearing_supported);
                    st.armed.store(ok);
                    return 0;
                }
                Sleep(1);
            }
            return 0;
        }
    } // namespace

    auto HookTraits<Tag>::install(const Addrs & /*addrs*/) -> bool {
        const auto &st = early::flip_model_state();
        if (!st.configured) {
            log::get()->info("FlipModel: disabled");
            return true;
        }
        if (!st.armed.load()) {
            log::get()->error("FlipModel: could not hook DXGI before the game started");
            return false;
        }
        log::get()->info(
            "FlipModel: armed early, tearing supported: {}; {} swap chains created so far, {} switched to flip model",
            st.tearing_supported.load(),
            st.chains_created.load(),
            st.chains_forced.load());
        return true;
    }
} // namespace hooks

namespace early {
    auto flip_model_state() -> FlipModelState & {
        static FlipModelState state;
        return state;
    }

    void install_flip_model(const FlipModelSettings &settings) {
        hooks::g_settings             = settings;
        flip_model_state().configured = settings.enabled;
        flip_model_state().frame_generation = settings.frame_generation;
        flip_model_state().requested = settings.frame_generation;
        if (HANDLE t = CreateThread(nullptr, 0, &hooks::wait_for_dxgi, nullptr, 0, nullptr)) {
            CloseHandle(t);
        }
    }
} // namespace early
