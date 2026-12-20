#include "hooks/proxy_present.hpp"

#include <cstdint>
#include <cstdio>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <d3d11_4.h>
#include <d3d12.h>
#include <deque>
#include <dxgi1_6.h>
#include <format>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <wrl/client.h>

#include <Windows.h>

#include "logger.hpp" // IWYU pragma: keep

#include "hooks/hooks.hpp"
#include "hooks/fsr_fg.hpp"
#include "hooks/antilag.hpp"
#include "hooks/streamline_fg.hpp"
#include "hooks/xess_fg.hpp"

// The game's side, one slot of shared textures per frame:
//   TXAA/DLAA resolve: copy depth and motion vectors into the slot
//   HUD pass:          copy the back buffer so far (optional)
//   Present:           copy the back buffer; signal the shared fence; flush;
//                      queue the slot for the presenter thread and return
// Presenter thread (ours), so neither the game's job threads nor its main
// thread wait for frame generation pacing:
//   D3D12: wait for the shared fence; copy to the back buffer; prepare or tag
//   inputs for the selected provider; Present; signal.
// At most kQueued frames wait
// for the presenter; past that the game's Present waits, as a real one would.

namespace proxy_present {
    namespace {
        using Microsoft::WRL::ComPtr;
        using Tag = game::FrameGenerationHook;

        using FG = early::FrameGeneration;
        auto direct() -> bool {
            return early::flip_model_state().frame_generation == FG::off;
        }
        auto use_fsr() -> bool {
            return early::flip_model_state().frame_generation == early::FrameGeneration::fsr;
        }
        auto use_xess() -> bool {
            return early::flip_model_state().frame_generation == early::FrameGeneration::xess;
        }
        auto use_streamline() -> bool {
            return early::flip_model_state().frame_generation == early::FrameGeneration::dlss;
        }
        std::atomic<bool> g_fsr_generating {false};
        std::atomic<float> g_auto_cap {0.0F}; // base rate for FSR and XeSS

        // Streamline doesn't see FSR's interpolated presents. Round the VRR
        // output limit first so odd limits (171 FPS) retain the half frame.
        auto base_rate(double hz) -> float {
            return static_cast<float>(std::round(hz - 0.00028 * hz * hz) * 0.5);
        }

        auto display_cap(HMONITOR monitor) -> float {
            MONITORINFOEXW info {};
            info.cbSize = sizeof(info);
            if (!GetMonitorInfoW(monitor, &info))
                return 0.0F;

            // EnumDisplaySettings truncates fractional rates (e.g. 179.98 Hz).
            UINT32 count {}, modes {};
            if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &count, &modes) == ERROR_SUCCESS) {
                std::vector<DISPLAYCONFIG_PATH_INFO> paths(count);
                std::vector<DISPLAYCONFIG_MODE_INFO> config(modes);
                if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &count, paths.data(), &modes,
                                       config.data(), nullptr) == ERROR_SUCCESS) {
                    paths.resize(count);
                    for (const auto &path : paths) {
                        DISPLAYCONFIG_SOURCE_DEVICE_NAME name {};
                        name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(name),
                                       path.sourceInfo.adapterId, path.sourceInfo.id};
                        const auto rate = path.targetInfo.refreshRate;
                        if (rate.Denominator && rate.Numerator &&
                            DisplayConfigGetDeviceInfo(&name.header) == ERROR_SUCCESS &&
                            wcscmp(name.viewGdiDeviceName, info.szDevice) == 0)
                            return base_rate(static_cast<double>(rate.Numerator) /
                                             rate.Denominator);
                    }
                }
            }
            DEVMODEW mode {};
            mode.dmSize = sizeof(mode);
            return EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode)
                       ? base_rate(mode.dmDisplayFrequency)
                       : 0.0F;
        }

        constexpr UINT        kBuffers = 3;
        constexpr UINT        kSlots   = 6;
        constexpr std::size_t kQueued  = 1;
        constexpr DWORD       kWaitMs  = 2000;
        // Scene frames in a row before frames are generated (after a menu or load).
        constexpr int kWarmup = 10;

        auto failed(HRESULT hr, const char *what) -> bool {
            if (SUCCEEDED(hr)) {
                return false;
            }
            log::get()->error("ProxyPresent: {} failed (0x{:08X})",
                              what,
                              static_cast<std::uint32_t>(hr));
            return true;
        }

        auto identity(IUnknown *p) -> void * {
            IUnknown *id = nullptr;
            if (p != nullptr && SUCCEEDED(p->QueryInterface(IID_PPV_ARGS(&id)))) {
                id->Release();
            }
            return id;
        }

        // One texture in both APIs.
        struct Shared {
            ComPtr<ID3D12Resource>  tex12;
            ComPtr<ID3D11Texture2D> tex11;
        };

        struct Slot {
            Shared color;
            Shared depth;
            Shared motion;
            Shared hudless;
            // Of depth and motion: the render size, below the display's with DLSS.
            UINT width  = 0;
            UINT height = 0;
            // Filled since the last Present; guarded by State::mutex.
            bool                  has_inputs  = false;
            bool                  has_hudless = false;
            streamline_fg::Camera camera;
        };

        struct Frame {
            UINT                  slot         = 0;
            std::uint64_t         shared_value = 0;
            UINT                  sync         = 0;
            bool                  tear         = false;
            std::uint32_t         id           = 0;
            bool                  has_inputs   = false;
            bool                  has_hudless  = false;
            bool                  generate     = false;
            streamline_fg::Camera camera;
        };

        struct State {
            std::mutex        mutex;
            bool              ready  = false;
            bool              broken = false; // resize failed; skip presents until the next one
            HWND              window = nullptr;
            void             *device = nullptr; // identity of the game's D3D11 device
            std::vector<HWND> hidden;

            ComPtr<ID3D11Device5>        dev11;
            ComPtr<ID3D11DeviceContext4> ctx11;
            ComPtr<ID3D11Fence>          fence11;

            ComPtr<IDXGIFactory4>      factory;
            ComPtr<ID3D12Device>       dev12;
            ComPtr<ID3D12CommandQueue> queue;
            ComPtr<IDXGISwapChain3>    chain;
            ComPtr<ID3D12Fence>        shared12; // signalled by D3D11, waited on by D3D12
            std::uint64_t              shared_value = 0;
            ComPtr<ID3D12Fence>        fence;
            std::uint64_t              fence_value = 0; // presenter, or any thread after drain()

            std::array<ComPtr<ID3D12CommandAllocator>, kBuffers> allocators;
            std::array<std::uint64_t, kBuffers>                  allocator_busy {};
            ComPtr<ID3D12GraphicsCommandList>                    list;
            std::array<ComPtr<ID3D12Resource>, kBuffers>         backbuffers;
            std::array<Slot, kSlots>                             slots;
            UINT                                                 current = 0;
            bool opened = false; // the current slot is free to write

            UINT        width   = 0;
            UINT        height  = 0;
            DXGI_FORMAT format  = DXGI_FORMAT_UNKNOWN;
            bool        tearing = false;
            HANDLE      event   = nullptr; // game side
            int         warm    = 0;       // scene frames in a row

            int           binds        = 0; // of the back buffer this frame
            std::uint64_t scene_frames = 0;

            // Game -> presenter thread. The presenter never takes `mutex`.
            std::mutex                        qmutex;
            std::condition_variable           qcv;
            std::deque<Frame>                 pending;
            bool                              presenting = false; // presenter has a frame
            std::array<std::uint64_t, kSlots> slot_busy {};       // D3D12 fence: done with it
            HRESULT                           presented       = S_OK;
            HANDLE                            presenter_event = nullptr;
            int                               odd_results     = 0;
        };

        auto state() -> State & {
            static State s;
            return s;
        }

        // Read without locks by every Present in the process.
        std::atomic<void *> g_game {nullptr};       // identity of the game's swap chain
        std::atomic<bool>   g_running {false};      // game's chain attached
        std::atomic<void *> g_backbuffer {nullptr}; // the game's back buffer, not owned
        std::atomic<bool>   g_dumping {false};

        void wait_fence(State &s, std::uint64_t value, HANDLE event) {
            if (value == 0 || s.fence->GetCompletedValue() >= value) {
                return;
            }
            if (SUCCEEDED(s.fence->SetEventOnCompletion(value, event))) {
                WaitForSingleObject(event, kWaitMs);
            }
        }

        // Until the presenter thread has nothing queued or in hand; it then
        // leaves every D3D12 object alone until the next frame is queued.
        void drain(State &s) {
            std::unique_lock q(s.qmutex);
            s.qcv.wait(q, [&] { return s.pending.empty() && !s.presenting; });
        }

        void wait_idle(State &s) {
            if (s.queue && s.fence && SUCCEEDED(s.queue->Signal(s.fence.Get(), ++s.fence_value))) {
                wait_fence(s, s.fence_value, s.event);
            }
        }

        void drop_sized(State &s) {
            for (auto &slot : s.slots) {
                slot = {};
            }
            for (auto &b : s.backbuffers) {
                b.Reset();
            }
            s.slot_busy = {};
            s.opened    = false;
            s.warm      = 0;
            g_backbuffer.store(nullptr);
        }

        // Everything the game's context has recorded so far has run.
        void finish_d3d11(State &s) {
            if (!s.ctx11 || !s.fence11) {
                return;
            }
            s.ctx11->Signal(s.fence11.Get(), ++s.shared_value);
            s.ctx11->Flush();
            if (s.shared12->GetCompletedValue() < s.shared_value &&
                SUCCEEDED(s.shared12->SetEventOnCompletion(s.shared_value, s.event))) {
                WaitForSingleObject(s.event, kWaitMs);
            }
        }

        void pause_generation(State &s) {
            drain(s);
            // This frame's copies into the shared textures may still be queued,
            // and freeing those textures under them hangs the game's device.
            finish_d3d11(s);
            if (use_streamline())
                streamline_fg::pause();
            xess_fg::pause();
            wait_idle(s);
            if (use_fsr()) {
                g_fsr_generating.store(false);
                fsr_fg::pause();
            }
        }

        void release(State &s, bool switching = false) {
            pause_generation(s);
            if (!switching) {
                g_running.store(false);
                g_game.store(nullptr);
            }
            streamline_fg::detach();
            drop_sized(s);
            s.chain.Reset();
            if (direct() && s.ctx11)
                s.ctx11->Flush(); // retire the flip chain before reusing the HWND
            if (use_fsr()) {
                fsr_fg::shutdown();
                // The FSR presentation thread holds the Anti-Lag context until teardown.
                antilag::shutdown();
            }
            if (use_xess())
                xess_fg::shutdown();
            s.list.Reset();
            for (auto &a : s.allocators) {
                a.Reset();
            }
            s.allocator_busy = {};
            s.fence.Reset();
            s.shared12.Reset();
            s.fence11.Reset();
            s.queue.Reset();
            s.dev12.Reset();
            s.factory.Reset();
            s.ctx11.Reset();
            s.dev11.Reset();
            s.ready  = false;
            s.broken = false;
            s.device = nullptr;
            s.presented = S_OK;
            s.fence_value = 0;
            s.current = 0;
            s.binds = 0;
            g_dumping.store(false);
        }

        auto swap_chain_flags(const State &s) -> UINT {
            return s.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0U;
        }

        auto create_shared(State &s, DXGI_FORMAT format, UINT width, UINT height, Shared &out)
            -> bool {
            const D3D12_HEAP_PROPERTIES heap {D3D12_HEAP_TYPE_DEFAULT,
                                              D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                              D3D12_MEMORY_POOL_UNKNOWN,
                                              0,
                                              0};
            D3D12_RESOURCE_DESC desc {};
            desc.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width            = width;
            desc.Height           = height;
            desc.DepthOrArraySize = 1;
            desc.MipLevels        = 1;
            desc.Format           = format;
            desc.SampleDesc       = {1, 0};
            desc.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            desc.Flags            = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                         D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
            if (failed(s.dev12->CreateCommittedResource(&heap,
                                                        D3D12_HEAP_FLAG_SHARED,
                                                        &desc,
                                                        D3D12_RESOURCE_STATE_COMMON,
                                                        nullptr,
                                                        IID_PPV_ARGS(&out.tex12)),
                       "CreateCommittedResource (shared)")) {
                return false;
            }
            HANDLE handle = nullptr;
            if (failed(s.dev12->CreateSharedHandle(out.tex12.Get(),
                                                   nullptr,
                                                   GENERIC_ALL,
                                                   nullptr,
                                                   &handle),
                       "CreateSharedHandle")) {
                return false;
            }
            const HRESULT hr = s.dev11->OpenSharedResource1(handle, IID_PPV_ARGS(&out.tex11));
            CloseHandle(handle);
            return !failed(hr, "OpenSharedResource1");
        }

        // The slot's depth and motion at the render size. Keeps the old ones on failure.
        auto create_inputs(State &s, Slot &slot, UINT width, UINT height) -> bool {
            Shared depth;
            Shared motion;
            if (!create_shared(s, DXGI_FORMAT_R32_FLOAT, width, height, depth) ||
                !create_shared(s, DXGI_FORMAT_R16G16_FLOAT, width, height, motion)) {
                return false;
            }
            slot.depth  = std::move(depth);
            slot.motion = std::move(motion);
            slot.width  = width;
            slot.height = height;
            return true;
        }

        // Whether a scene of this size can fill the display: its own size, or a
        // smaller one of the same shape (give or take DLSS's rounding). Others
        // are side views.
        auto fits_display(const State &s, UINT width, UINT height) -> bool {
            if (width == s.width && height == s.height) {
                return true;
            }
            if (width == 0 || height == 0 || width > s.width || height > s.height) {
                return false;
            }
            const auto a = static_cast<std::int64_t>(width) * s.height;
            const auto b = static_cast<std::int64_t>(height) * s.width;
            return (a > b ? a - b : b - a) <=
                   2 * static_cast<std::int64_t>(std::max(s.width, s.height));
        }

        auto create_sized(State &s) -> bool {
            for (UINT i = 0; i < kBuffers; ++i) {
                if (failed(s.chain->GetBuffer(i, IID_PPV_ARGS(&s.backbuffers.at(i))),
                           "GetBuffer")) {
                    return false;
                }
            }
            for (auto &slot : s.slots) {
                if (!create_shared(s, s.format, s.width, s.height, slot.color) ||
                    !create_shared(s, s.format, s.width, s.height, slot.hudless) ||
                    !create_inputs(s, slot, s.width, s.height)) {
                    return false;
                }
            }
            return true;
        }

        auto init(State &s, IUnknown *device, HWND window) -> bool {
            if (s.event == nullptr) {
                s.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            }
            if (failed(device->QueryInterface(IID_PPV_ARGS(&s.dev11)), "ID3D11Device5")) {
                return false;
            }
            ComPtr<ID3D11DeviceContext3> ctx3;
            s.dev11->GetImmediateContext3(&ctx3);
            if (!ctx3 || failed(ctx3.As(&s.ctx11), "ID3D11DeviceContext4")) {
                return false;
            }
            ComPtr<IDXGIDevice>  dxgi_device;
            ComPtr<IDXGIAdapter> game_adapter;
            DXGI_ADAPTER_DESC    adesc {};
            if (failed(s.dev11.As(&dxgi_device), "IDXGIDevice") ||
                failed(dxgi_device->GetAdapter(&game_adapter), "IDXGIDevice::GetAdapter") ||
                failed(game_adapter->GetDesc(&adesc), "IDXGIAdapter::GetDesc")) {
                return false;
            }
            const bool fsr = use_fsr();
            if (direct()) {
                // Keep the game-owned swap chain stable across Off -> FG.
                // No D3D12 device, latency SDK or presenter queue while Off.
                DXGI_SWAP_CHAIN_DESC1 desc {};
                desc.Width = s.width;
                desc.Height = s.height;
                desc.Format = s.format;
                desc.SampleDesc.Count = 1;
                desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                desc.BufferCount = kBuffers;
                desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                desc.Flags = swap_chain_flags(s);
                ComPtr<IDXGISwapChain1> output;
                if (failed(game_adapter->GetParent(IID_PPV_ARGS(&s.factory)), "D3D11 factory") ||
                    failed(s.factory->CreateSwapChainForHwnd(s.dev11.Get(), window, &desc, nullptr,
                                                             nullptr, &output), "D3D11 output") ||
                    failed(output.As(&s.chain), "D3D11 swap chain"))
                    return false;
                s.factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
                return true;
            }
            if (use_xess() && !streamline_fg::reflex_disabled()) {
                log::get()->error("XeSS FG: cannot start XeLL while Reflex is enabled");
                return false;
            }
            // XeSS runs XeLL, which allows no other latency reduction.
            const bool started = (use_streamline() || (fsr && adesc.VendorId == 0x10DE)) &&
                                 streamline_fg::start(fsr);
            if (use_streamline() && !started) {
                return false;
            }

            HMODULE    d3d12 = LoadLibraryW(L"d3d12.dll");
            const auto create_device =
                d3d12 != nullptr ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(
                                       GetProcAddress(d3d12, "D3D12CreateDevice"))
                                 : nullptr;
            if (create_device == nullptr) {
                log::get()->error("ProxyPresent: d3d12.dll not available");
                return false;
            }
            ComPtr<IDXGIAdapter1> adapter;
            if (failed(CreateDXGIFactory2(0, IID_PPV_ARGS(&s.factory)), "CreateDXGIFactory2") ||
                failed(s.factory->EnumAdapterByLuid(adesc.AdapterLuid, IID_PPV_ARGS(&adapter)),
                       "EnumAdapterByLuid") ||
                failed(create_device(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&s.dev12)),
                       "D3D12CreateDevice")) {
                return false;
            }
            const bool reflex = started && streamline_fg::attach(s.dev12.Get());
            if (use_streamline() && !reflex) {
                return false;
            }
            if (fsr && !reflex && !(adesc.VendorId == 0x1002 && antilag::init(s.dev12.Get()))) {
                log::get()->info("FSR FG: using software pacing without driver latency reduction");
            }
            // Streamline's factory from here: the swap chain it makes is the
            // one DLSS-G works on.
            if (use_streamline()) {
                void      *p  = s.factory.Detach();
                const bool ok = streamline_fg::upgrade(&p);
                s.factory.Attach(static_cast<IDXGIFactory4 *>(p));
                if (!ok) {
                    return false;
                }
            }

            D3D12_COMMAND_QUEUE_DESC qdesc {};
            qdesc.Type     = D3D12_COMMAND_LIST_TYPE_DIRECT;
            qdesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
            if (failed(s.dev12->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&s.queue)),
                       "CreateCommandQueue") ||
                failed(s.dev12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence)),
                       "CreateFence")) {
                return false;
            }
            s.fence_value = 0;
            for (auto &a : s.allocators) {
                if (failed(s.dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                           IID_PPV_ARGS(&a)),
                           "CreateCommandAllocator")) {
                    return false;
                }
            }
            if (failed(s.dev12->CreateCommandList(0,
                                                  D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  s.allocators[0].Get(),
                                                  nullptr,
                                                  IID_PPV_ARGS(&s.list)),
                       "CreateCommandList")) {
                return false;
            }
            s.list->Close();

            // The fence D3D11 signals when a frame is copied out, waited on by D3D12.
            if (failed(s.dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&s.shared12)),
                       "CreateFence (shared)")) {
                return false;
            }
            s.shared_value = 0;
            HANDLE handle  = nullptr;
            if (failed(s.dev12->CreateSharedHandle(s.shared12.Get(),
                                                   nullptr,
                                                   GENERIC_ALL,
                                                   nullptr,
                                                   &handle),
                       "CreateSharedHandle (fence)")) {
                return false;
            }
            const HRESULT hr = s.dev11->OpenSharedFence(handle, IID_PPV_ARGS(&s.fence11));
            CloseHandle(handle);
            if (failed(hr, "OpenSharedFence")) {
                return false;
            }

            DXGI_SWAP_CHAIN_DESC1 desc {};
            desc.Width       = s.width;
            desc.Height      = s.height;
            desc.Format      = s.format;
            desc.SampleDesc  = {1, 0};
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.BufferCount = kBuffers;
            desc.Scaling     = DXGI_SCALING_STRETCH;
            desc.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            desc.AlphaMode   = DXGI_ALPHA_MODE_IGNORE;
            desc.Flags       = swap_chain_flags(s);
            ComPtr<IDXGISwapChain1> created;
            if (use_fsr()) {
                if (!fsr_fg::create(s.factory.Get(), s.queue.Get(), window, desc, &s.chain))
                    return false;
            } else if (use_xess()) {
                if (!xess_fg::create(s.dev12.Get(),
                                     s.factory.Get(),
                                     s.queue.Get(),
                                     window,
                                     desc,
                                     hooks::registry()
                                             .config<game::DlaaHook>()
                                             .depth_inverted.get() == 1,
                                     &s.chain))
                    return false;
            } else if (failed(s.factory->CreateSwapChainForHwnd(s.queue.Get(),
                                                                window,
                                                                &desc,
                                                                nullptr,
                                                                nullptr,
                                                                &created),
                              "CreateSwapChainForHwnd") ||
                       failed(created.As(&s.chain), "IDXGISwapChain3")) {
                return false;
            }
            s.factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
            if (!create_sized(s)) {
                return false;
            }
            log::get()->info(
                "ProxyPresent: presenting {}x{} format {} through D3D12 (tearing {}, {} buffers, {} slots)",
                s.width,
                s.height,
                static_cast<int>(s.format),
                s.tearing,
                kBuffers,
                kSlots);
            return true;
        }

        auto provider_name(FG mode) -> const char * {
            switch (mode) {
                case FG::fsr: return "FSR";
                case FG::dlss: return "DLSS";
                case FG::xess: return "XeSS";
                default: return "Off";
            }
        }

        // The watcher publishes only a request. Never touch DXGI there:
        // the old presenter must finish before any provider state changes.
        auto switch_output(State &s, IUnknown *device, FG requested) -> bool {
            auto &flip = early::flip_model_state();
            const FG previous = flip.frame_generation.load();
            log::get()->info("Frame Generation: switching {} -> {}", provider_name(previous),
                             provider_name(requested));
            if (s.ready)
                release(s, true);
            auto open = [&](FG mode) {
                flip.frame_generation.store(mode);
                if (!init(s, device, s.window)) {
                    release(s, true);
                    return false;
                }
                s.device = identity(device);
                s.ready = true;
                return true;
            };
            if (open(requested))
                return true;
            log::get()->warn("Frame Generation: {} unavailable, restoring presentation",
                             provider_name(requested));
            const bool restored = (previous != requested && open(previous)) ||
                                  (previous != FG::off && open(FG::off));
            flip.requested.compare_exchange_strong(requested, flip.frame_generation.load());
            return restored;
        }

        // The hidden windows live on a thread of ours that pumps messages.
        // Windows sends messages to every top-level window (and waits for the
        // reply) on display and setting changes; a window owned by a game
        // thread that never pumps would hang whoever sent them. It would also
        // be destroyed with that thread.
        constexpr UINT       kMakeWindow = WM_APP + 1;
        const wchar_t *const kClass      = L"TonkaPatchProxyPresent";
        HWND                 g_manager   = nullptr; // message-only, on the window thread

        auto CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
            if (msg == WM_DISPLAYCHANGE)
                g_auto_cap.store(0.0F);
            if (hwnd == g_manager && msg == kMakeWindow) {
                // Never shown: the game's swap chain lives on it so its calls
                // keep working, while our swap chain owns the real window.
                return reinterpret_cast<LRESULT>(
                    CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                    kClass,
                                    L"TonkaPatch proxy",
                                    WS_POPUP,
                                    0,
                                    0,
                                    static_cast<int>(wp),
                                    static_cast<int>(lp),
                                    nullptr,
                                    nullptr,
                                    GetModuleHandleW(nullptr),
                                    nullptr));
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }

        DWORD WINAPI window_thread(LPVOID ready) {
            WNDCLASSEXW wc {};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = window_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.lpszClassName = kClass;
            RegisterClassExW(&wc);
            g_manager = CreateWindowExW(0,
                                        kClass,
                                        L"",
                                        0,
                                        0,
                                        0,
                                        0,
                                        0,
                                        HWND_MESSAGE,
                                        nullptr,
                                        GetModuleHandleW(nullptr),
                                        nullptr);
            SetEvent(static_cast<HANDLE>(ready));
            MSG msg {};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            return 0;
        }

        auto hidden_window(State &s, UINT width, UINT height) -> HWND {
            static std::once_flag once;
            std::call_once(once, [] {
                HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr); // kept for the process
                if (HANDLE t = CreateThread(nullptr, 0, &window_thread, ready, 0, nullptr)) {
                    WaitForSingleObject(ready, 5000);
                    CloseHandle(t);
                }
            });
            if (g_manager == nullptr) {
                log::get()->error("ProxyPresent: window thread failed");
                return nullptr;
            }
            // A new one per game swap chain: the old chain may still be alive
            // on the previous one while the game makes its replacement.
            DWORD_PTR result = 0;
            if (SendMessageTimeoutW(g_manager,
                                    kMakeWindow,
                                    width,
                                    static_cast<LPARAM>(height),
                                    SMTO_BLOCK,
                                    5000,
                                    &result) == 0 ||
                result == 0) {
                log::get()->error("ProxyPresent: hidden window failed ({})", GetLastError());
                return nullptr;
            }
            HWND hwnd = reinterpret_cast<HWND>(result); // NOLINT
            s.hidden.push_back(hwnd);
            return hwnd;
        }

        auto resize(State &s, UINT width, UINT height, DXGI_FORMAT format) -> bool {
            pause_generation(s);
            drop_sized(s);
            s.allocator_busy = {};
            s.broken         = true;
            const HRESULT hr =
                s.chain->ResizeBuffers(kBuffers, width, height, format, swap_chain_flags(s));
            log::get()->info("ProxyPresent: resizing to {}x{} format {} (0x{:08X})",
                             width,
                             height,
                             static_cast<int>(format),
                             static_cast<std::uint32_t>(hr));
            if (failed(hr, "ResizeBuffers")) {
                return false;
            }
            s.width  = width;
            s.height = height;
            s.format = format;
            if (!direct() && !create_sized(s)) {
                return false;
            }
            s.broken = false;
            return true;
        }

        // XeLL has its own limiter, for presented frames. Its settings may only
        // change while the GPU is idle, so finish what both devices have first.
        void update_xess_cap(State &s) {
            const float configured = hooks::registry().config<Tag>().base_fps_cap.get();
            const float base       = configured == 0.0F ? g_auto_cap.load() : configured;
            const float output     = base > 0.0F ? base * 2.0F : 0.0F;
            if (output == xess_fg::output_cap() || (configured == 0.0F && base == 0.0F))
                return;
            drain(s);
            finish_d3d11(s);
            wait_idle(s);
            xess_fg::set_output_cap(output);
        }

        // The current slot, once D3D12 is done with the frame it held last.
        // There are more slots than frames that can be queued or presenting, so
        // it is never one the presenter still has to show.
        auto open_slot(State &s) -> Slot & {
            Slot &slot = s.slots.at(s.current);
            if (!s.opened) {
                std::uint64_t busy = 0;
                {
                    const std::scoped_lock q(s.qmutex);
                    busy = s.slot_busy.at(s.current);
                }
                wait_fence(s, busy, s.event);
                slot.has_inputs  = false;
                slot.has_hudless = false;
                s.opened         = true;
            }
            return slot;
        }

        // One queued frame on the presenter thread: the D3D12 half of a Present.
        void present_frame(State &s, const Frame &f) {
            const Slot &slot = s.slots.at(f.slot);
            // Optionally wait on the CPU before queuing the D3D12 work.
            if (hooks::registry().config<Tag>().wait_for_gpu.get() &&
                s.shared12->GetCompletedValue() < f.shared_value &&
                SUCCEEDED(s.shared12->SetEventOnCompletion(f.shared_value, s.presenter_event))) {
                WaitForSingleObject(s.presenter_event, kWaitMs);
            }
            s.queue->Wait(s.shared12.Get(), f.shared_value);
            const UINT index = s.chain->GetCurrentBackBufferIndex();
            wait_fence(s, s.allocator_busy.at(index), s.presenter_event);
            auto &alloc = s.allocators.at(index);
            alloc->Reset();
            s.list->Reset(alloc.Get(), nullptr);
            D3D12_RESOURCE_BARRIER barrier {};
            barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource   = s.backbuffers.at(index).Get();
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
            barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
            s.list->ResourceBarrier(1, &barrier);
            s.list->CopyResource(s.backbuffers.at(index).Get(), slot.color.tex12.Get());
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            s.list->ResourceBarrier(1, &barrier);

            streamline_fg::Inputs in;
            in.depth           = slot.depth.tex12.Get();
            in.motion          = slot.motion.tex12.Get();
            in.hudless         = f.has_hudless ? slot.hudless.tex12.Get() : nullptr;
            in.width           = slot.width;
            in.height          = slot.height;
            in.output_width    = s.width;
            in.output_height   = s.height;
            in.camera          = f.camera;
            const auto *inputs = f.has_inputs ? &in : nullptr;
            if (use_fsr()) {
                g_fsr_generating.store(fsr_fg::prepare(s.list.Get(), inputs, f.generate));
            }
            s.list->Close();
            ID3D12CommandList *const lists[] {s.list.Get()};
            s.queue->ExecuteCommandLists(1, lists);
            s.queue->Signal(s.fence.Get(), ++s.fence_value);
            s.allocator_busy.at(index) = s.fence_value;

            if (use_streamline()) {
                streamline_fg::prepare(f.id, inputs, f.generate);
            } else if (use_xess()) {
                xess_fg::prepare(f.id, inputs, f.generate);
            } else {
                antilag::mark_end_of_frame_rendering(s.chain.Get());
            }
            if (use_xess())
                xess_fg::present_start(f.id);
            else
                streamline_fg::present_start(f.id);
            const HRESULT hr = s.chain->Present(f.sync, f.tear ? DXGI_PRESENT_ALLOW_TEARING : 0U);
            if (use_xess())
                xess_fg::present_end(f.id);
            else
                streamline_fg::present_end(f.id);
            // Keep the shared slot alive through work submitted during Present.
            s.queue->Signal(s.fence.Get(), ++s.fence_value);

            if (hr != S_OK && hr != s.presented && s.odd_results < 50) {
                ++s.odd_results;
                log::get()->info("ProxyPresent: Present returned 0x{:08X}",
                                 static_cast<std::uint32_t>(hr));
            }
            {
                const std::scoped_lock q(s.qmutex);
                s.slot_busy.at(f.slot) = s.fence_value;
                s.presented            = hr;
            }
        }

        DWORD WINAPI presenter_thread(LPVOID /*unused*/) {
            SetThreadDescription(GetCurrentThread(), L"TonkaPatch presenter");
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            auto &s = state();
            for (;;) {
                Frame f {};
                {
                    std::unique_lock q(s.qmutex);
                    s.qcv.wait(q, [&] { return !s.pending.empty(); });
                    f = s.pending.front();
                    s.pending.pop_front();
                    s.presenting = true;
                }
                s.qcv.notify_all();
                present_frame(s, f);
                {
                    const std::scoped_lock q(s.qmutex);
                    s.presenting = false;
                }
                s.qcv.notify_all();
            }
        }

        void start_presenter(State &s) {
            static std::once_flag once;
            std::call_once(once, [&] {
                s.presenter_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (HANDLE t = CreateThread(nullptr, 0, &presenter_thread, nullptr, 0, nullptr)) {
                    CloseHandle(t);
                }
            });
        }

        // Diagnostic (HudDump): a texture as a half-size BMP next to the ASI.
        void dump_bmp(State &s, ID3D11Texture2D *tex, const std::string &name) {
            D3D11_TEXTURE2D_DESC d {};
            tex->GetDesc(&d);
            const bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                              d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            d.Usage          = D3D11_USAGE_STAGING;
            d.BindFlags      = 0;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            d.MiscFlags      = 0;
            ComPtr<ID3D11Texture2D> copy;
            if (FAILED(s.dev11->CreateTexture2D(&d, nullptr, &copy))) {
                return;
            }
            s.ctx11->CopyResource(copy.Get(), tex);
            D3D11_MAPPED_SUBRESOURCE map {};
            if (FAILED(s.ctx11->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &map))) {
                return;
            }
            char exe[MAX_PATH] {};
            GetModuleFileNameA(nullptr, exe, MAX_PATH);
            std::string dir = exe;
            dir.resize(dir.find_last_of('\\') + 1);
            dir += "WD_TonkaPatch_hud";
            CreateDirectoryA(dir.c_str(), nullptr);
            FILE *file = nullptr;
            if (fopen_s(&file, std::format("{}\\{}.bmp", dir, name).c_str(), "wb") == 0 &&
                file != nullptr) {
                const UINT       w = d.Width / 2;
                const UINT       h = d.Height / 2;
                BITMAPFILEHEADER fh {};
                BITMAPINFOHEADER ih {};
                fh.bfType     = 0x4D42;
                fh.bfOffBits  = sizeof(fh) + sizeof(ih);
                fh.bfSize     = fh.bfOffBits + (w * h * 4);
                ih.biSize     = sizeof(ih);
                ih.biWidth    = static_cast<LONG>(w);
                ih.biHeight   = -static_cast<LONG>(h);
                ih.biPlanes   = 1;
                ih.biBitCount = 32;
                std::fwrite(&fh, sizeof(fh), 1, file);
                std::fwrite(&ih, sizeof(ih), 1, file);
                std::vector<std::uint32_t> line(w);
                for (UINT y = 0; y < h; ++y) {
                    const auto *src = reinterpret_cast<const std::uint32_t *>(
                        static_cast<const std::byte *>(map.pData) +
                        (static_cast<std::size_t>(y) * 2 * map.RowPitch));
                    for (UINT x = 0; x < w; ++x) {
                        const std::uint32_t p = src[static_cast<std::size_t>(x) * 2]; // NOLINT
                        line[x] = rgba ? (p & 0xFF00FF00U) | ((p & 0xFFU) << 16U) |
                                             ((p >> 16U) & 0xFFU)
                                       : p;
                    }
                    std::fwrite(line.data(), 4, w, file);
                }
                std::fclose(file);
            }
            s.ctx11->Unmap(copy.Get(), 0);
        }
    } // namespace

    auto create(IUnknown *d3d11_device, HWND window, UINT width, UINT height, DXGI_FORMAT format,
                bool tearing) -> HWND {
        auto                  &s = state();
        const std::scoped_lock lock(s.mutex);
        ComPtr<ID3D11Device>   check;
        if (d3d11_device == nullptr || window == nullptr || IsWindow(window) == FALSE ||
            FAILED(d3d11_device->QueryInterface(IID_PPV_ARGS(&check)))) {
            return nullptr;
        }
        g_running.store(false);
        g_game.store(nullptr);
        g_backbuffer.store(nullptr);
        if (width == 0 || height == 0) {
            RECT rc {};
            GetClientRect(window, &rc);
            width  = width != 0 ? width : static_cast<UINT>(std::max<LONG>(rc.right - rc.left, 1));
            height =
                height != 0 ? height : static_cast<UINT>(std::max<LONG>(rc.bottom - rc.top, 1));
        }
        // The game remakes its swap chain on a resolution change: ours stays,
        // and is resized at the first Present of the new one.
        const bool keep = s.ready && s.device == identity(d3d11_device) && s.window == window;
        if (s.ready && !keep) {
            log::get()->info("ProxyPresent: new device or window, starting over");
            release(s);
        }
        if (!keep) {
            s.window  = window;
            s.width   = width;
            s.height  = height;
            s.format  = format;
            s.tearing = tearing;
            if (!switch_output(s, d3d11_device, early::flip_model_state().requested.load())) {
                log::get()->error("ProxyPresent: unavailable, the game presents normally");
                release(s);
                return nullptr;
            }
        }
        HWND hidden = hidden_window(s, width, height);
        if (hidden == nullptr) {
            release(s);
            return nullptr;
        }
        start_presenter(s);
        s.ready  = true;
        s.device = identity(d3d11_device);
        return hidden;
    }

    void attach(IUnknown *game_chain) {
        auto                  &s = state();
        const std::scoped_lock lock(s.mutex);
        if (s.ready) {
            g_game.store(identity(game_chain));
            g_running.store(true);
        }
    }

    void cancel() {
        auto                  &s = state();
        const std::scoped_lock lock(s.mutex);
        if (s.ready) {
            log::get()->warn("ProxyPresent: the game's swap chain failed on the hidden window");
            release(s);
        }
    }

    auto real_window(HWND window) -> HWND {
        auto                  &s = state();
        const std::scoped_lock lock(s.mutex);
        return std::ranges::find(s.hidden, window) != s.hidden.end() ? s.window : window;
    }

    auto owns(IUnknown *chain) -> bool {
        return g_running.load(std::memory_order_acquire) && identity(chain) == g_game.load();
    }

    auto bypass(IUnknown *chain) -> bool {
        return g_running.load(std::memory_order_acquire) && identity(chain) != g_game.load();
    }

    auto present(IUnknown *chain, UINT sync, UINT flags, HRESULT &result) -> bool {
        if (!g_running.load(std::memory_order_acquire) || identity(chain) != g_game.load()) {
            return false;
        }
        auto                  &s = state();
        const std::scoped_lock lock(s.mutex);
        result = S_OK;
        if ((flags & DXGI_PRESENT_TEST) != 0) {
            const std::scoped_lock q(s.qmutex);
            result = s.presented == DXGI_STATUS_OCCLUDED ? DXGI_STATUS_OCCLUDED : S_OK;
            return true;
        }
        ComPtr<IDXGISwapChain>  sc;
        ComPtr<ID3D11Texture2D> bb;
        if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&sc))) ||
            FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb)))) {
            return true;
        }
        D3D11_TEXTURE2D_DESC bd {};
        bb->GetDesc(&bd);
        const auto &flip = early::flip_model_state();
        const FG requested = flip.requested.load();
        if (!s.ready || requested != flip.frame_generation.load()) {
            ComPtr<ID3D11Device> device;
            bb->GetDevice(&device);
            if (!switch_output(s, device.Get(), requested)) {
                result = DXGI_ERROR_DEVICE_RESET;
                return true;
            }
        }
        if (s.broken || bd.Width != s.width || bd.Height != s.height || bd.Format != s.format) {
            if (!resize(s, bd.Width, bd.Height, bd.Format)) {
                return true;
            }
        }
        if (direct()) {
            ComPtr<ID3D11Texture2D> output;
            result = s.chain->GetBuffer(0, IID_PPV_ARGS(&output));
            if (SUCCEEDED(result)) {
                s.ctx11->CopyResource(output.Get(), bb.Get());
                result = s.chain->Present(sync, flags);
            }
            return true;
        }
        g_backbuffer.store(bb.Get());
        if (use_fsr() || use_xess()) {
            static HMONITOR last_monitor {};
            static unsigned check_display {};
            if (check_display++ % 120 == 0) {
                const auto monitor = MonitorFromWindow(s.window, MONITOR_DEFAULTTONEAREST);
                if (monitor != last_monitor || !g_auto_cap.load()) {
                    last_monitor = monitor;
                    const float cap = display_cap(monitor);
                    g_auto_cap.store(cap);
                    log::get()->info("{} FG: automatic pacing {:.1f} base / {:.0f} output FPS",
                                     use_fsr() ? "FSR" : "XeSS", cap, cap * 2.0F);
                }
            }
        }
        if (use_xess())
            update_xess_cap(s);
        const std::uint32_t id = use_xess() ? xess_fg::take_frame() : streamline_fg::take_frame();

        // Back-pressure: wait while the presenter is a frame behind, as the
        // game's own Present would block on a full queue.
        HRESULT last = S_OK;
        {
            std::unique_lock q(s.qmutex);
            s.qcv.wait(q, [&] { return s.pending.size() < kQueued; });
            last = s.presented;
        }
        Slot &slot = open_slot(s);

        s.ctx11->CopyResource(slot.color.tex11.Get(), bb.Get());
        const bool dumped = g_dumping.exchange(false);
        if (dumped) {
            dump_bmp(s, bb.Get(), "final");
            log::get()->info("FrameGen: saved the back buffer at each of its {} uses", s.binds);
        }
        s.ctx11->Signal(s.fence11.Get(), ++s.shared_value);
        s.ctx11->Flush();

        auto &reg = hooks::registry();
        Frame f;
        f.slot         = s.current;
        f.shared_value = s.shared_value;
        f.sync         = use_xess() ? std::min(sync, 1U) : sync; // XeLL allows no other intervals
        f.tear         = s.tearing && sync == 0 && (flags & DXGI_PRESENT_ALLOW_TEARING) != 0;
        f.id           = id;
        f.has_inputs   = slot.has_inputs;
        f.has_hudless  = slot.has_inputs && slot.has_hudless;
        f.camera       = slot.camera;
        // Menus can still render a 3D scene. Stop interpolation and the base cap.
        const bool scene = slot.has_inputs && !hooks::frame_generation::in_menu();
        s.warm           = scene ? std::min(s.warm + 1, kWarmup) : 0;
        f.generate =
            s.warm >= kWarmup && reg.enabled<Tag>() && reg.config<Tag>().generate.get();
        {
            const std::scoped_lock q(s.qmutex);
            s.pending.push_back(f);
        }
        s.qcv.notify_all();

        hooks::frame_generation::frame_presented(dumped);
        // About 20 s into the scene and every minute or so after, three times.
        if (slot.has_inputs && ++s.scene_frames % 4000 == 1500 && s.scene_frames < 12000 &&
            reg.config<Tag>().hud_dump.get()) {
            g_dumping.store(true);
        }
        s.binds   = 0;
        s.current = (s.current + 1) % kSlots;
        s.opened  = false;
        result = FAILED(last) ? last : S_OK;
        return true;
    }

    auto resize_size(IUnknown *chain, UINT &width, UINT &height) -> bool {
        if (!g_running.load() || identity(chain) != g_game.load()) {
            return false;
        }
        auto                  &s = state();
        const std::scoped_lock lock(s.mutex);
        RECT                   rc {};
        if (GetClientRect(s.window, &rc) == FALSE) {
            return false;
        }
        if (width == 0) {
            width = static_cast<UINT>(std::max<LONG>(rc.right - rc.left, 1));
        }
        if (height == 0) {
            height = static_cast<UINT>(std::max<LONG>(rc.bottom - rc.top, 1));
        }
        return true;
    }

    auto fsr_base_cap(float configured) -> float {
        if (!g_fsr_generating.load())
            return 0.0F;
        return configured == 0.0F ? g_auto_cap.load() : configured;
    }

    auto wants_inputs() -> bool {
        return g_running.load(std::memory_order_acquire) &&
               (use_fsr() || xess_fg::active() || streamline_fg::active());
    }

    auto dumping() -> bool {
        return g_dumping.load(std::memory_order_relaxed);
    }

    void submit_inputs(ID3D11DeviceContext         *ctx,
                       ID3D11Texture2D             *depth,
                       ID3D11Texture2D             *motion,
                       UINT                         width,
                       UINT                         height,
                       const streamline_fg::Camera &camera) {
        if (!wants_inputs()) {
            return;
        }
        auto                  &s = state();
        const std::scoped_lock lock(s.mutex);
        if (!s.ready || s.broken || !fits_display(s, width, height)) {
            return;
        }
        Slot &slot = open_slot(s);
        if (slot.width != width || slot.height != height) {
            // First use at this render size. Never free textures D3D12 may
            // still read: open_slot's wait can time out.
            std::uint64_t busy = 0;
            {
                const std::scoped_lock q(s.qmutex);
                busy = s.slot_busy.at(s.current);
            }
            if (s.fence->GetCompletedValue() < busy || !create_inputs(s, slot, width, height)) {
                return;
            }
        }
        ctx->CopyResource(slot.depth.tex11.Get(), depth);
        ctx->CopyResource(slot.motion.tex11.Get(), motion);
        slot.camera     = camera;
        slot.has_inputs = true;
    }

    auto is_backbuffer(ID3D11Resource *target) -> bool {
        return target && target == g_backbuffer.load() && !use_streamline();
    }

    auto capture_hudless(ID3D11DeviceContext *ctx, ID3D11Resource *target) -> bool {
        if (!is_backbuffer(target))
            return false;
        auto                  &s = state();
        const std::scoped_lock lock(s.mutex);
        auto                  &slot = s.slots.at(s.current);
        if (!s.ready || s.broken || !s.opened || !slot.has_inputs ||
            hooks::registry().config<Tag>().hud_pass.get() != 0)
            return false;
        ctx->CopyResource(slot.hudless.tex11.Get(), target);
        slot.has_hudless = true;
        return true;
    }

    auto target_bound(ID3D11DeviceContext *ctx, ID3D11RenderTargetView *target) -> bool {
        void *const bb = g_backbuffer.load(std::memory_order_acquire);
        if (bb == nullptr || target == nullptr) {
            return false;
        }
        ComPtr<ID3D11Resource>  res;
        ComPtr<ID3D11Texture2D> tex;
        target->GetResource(&res);
        if (FAILED(res.As(&tex)) || tex.Get() != bb ||
            ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
            return false;
        }
        auto                  &s = state();
        const std::scoped_lock lock(s.mutex);
        if (!s.ready || s.broken || !s.slots.at(s.current).hudless.tex11) {
            return true;
        }
        ++s.binds;
        if (g_dumping.load() && s.binds <= 8) {
            dump_bmp(s, tex.Get(), std::format("bind{}", s.binds));
        }
        Slot &slot = s.slots.at(s.current);
        if (s.opened && slot.has_inputs &&
            s.binds == hooks::registry().config<Tag>().hud_pass.get()) {
            ctx->CopyResource(slot.hudless.tex11.Get(), tex.Get());
            slot.has_hudless = true;
        }
        return true;
    }
} // namespace proxy_present
