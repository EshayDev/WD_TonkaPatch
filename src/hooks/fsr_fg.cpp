#include "hooks/fsr_fg.hpp"

#include <cmath>
#include <cstdint>

#include <algorithm>
#include <chrono>
#include <ffx_api/dx12/ffx_api_dx12.h>
#include <ffx_api/ffx_api.h>
#include <ffx_api/ffx_api_loader.h>
#include <ffx_api/ffx_framegeneration.h>
#include <string>
#include <wrl/client.h>

#include "logger.hpp"

#include "hooks/streamline_fg.hpp"

namespace fsr_fg {
    namespace {
        using Clock = std::chrono::steady_clock;
        using Microsoft::WRL::ComPtr;

        struct State {
            ffxFunctions          api {};
            ffxContext            swap   = nullptr;
            ffxContext            effect = nullptr;
            IDXGISwapChain4      *chain  = nullptr; // The swap context owns a separate reference.
            DXGI_SWAP_CHAIN_DESC1 desc {};
            DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen {};
            ComPtr<ID3D12Device>            device;
            std::uint64_t                   id        = 0;
            std::uint64_t                   callbacks = 0;
            std::uint64_t                   generated = 0;
            Clock::time_point               previous {};
            bool                            inverted = false;
            bool                            enabled  = false;
            bool                            reset    = true;
            bool                            hudless  = false;
            bool                            failed   = false;
        };

        // The presenter lives until process teardown. Never release its D3D12
        // objects under the loader lock.
        State &s = *new State;

        auto load() -> HMODULE {
            HMODULE self = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(&load),
                                    &self)) {
                return nullptr;
            }
            std::wstring path(32768, L'\0');
            const DWORD  length =
                GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()));
            if (!length || length >= path.size()) {
                return nullptr;
            }
            path.resize(length);
            path.resize(path.find_last_of(L"\\/") + 1);
            return LoadLibraryW((path + L"amd_fidelityfx_dx12.dll").c_str());
        }

        auto ok(ffxReturnCode_t code, const char *operation) -> bool {
            if (code == FFX_API_RETURN_OK) {
                return true;
            }
            if (!s.failed) {
                log::get()->error("FSR FG: {} failed ({}), disabling generation", operation, code);
            }
            s.failed = true;
            return false;
        }

        // With async workloads off the swapchain calls this inside Present, before
        // the proxy signals the slot fence. No textures are borrowed past that fence.
        auto interpolate(ffxDispatchDescFrameGeneration *frame, void *) -> ffxReturnCode_t {
            frame->reset      = frame->reset || s.reset;
            const auto result = s.api.Dispatch(&s.effect, &frame->header);
            ++s.callbacks;
            if (ok(result, "interpolation")) {
                s.generated += frame->numGeneratedFrames;
                if (s.callbacks == 1 || s.callbacks % 600 == 0) {
                    log::get()->info("FSR FG: {} callbacks, {} frames dispatched (id {}, reset {}, HUD-less {})",
                                     s.callbacks,
                                     s.generated,
                                     frame->frameID,
                                     frame->reset,
                                     s.hudless);
                }
            }
            return result;
        }

        auto configure(ID3D12Resource *hudless, bool enable) -> bool {
            ffxConfigureDescFrameGeneration config {};
            config.header.type             = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
            config.swapChain               = s.chain;
            config.frameID                 = s.id;
            config.frameGenerationEnabled  = enable;
            config.allowAsyncWorkloads     = false;
            config.frameGenerationCallback = enable ? interpolate : nullptr;
            config.generationRect          = {0,
                                              0,
                                              static_cast<int>(s.desc.Width),
                                              static_cast<int>(s.desc.Height)};
            if (hudless) {
                config.HUDLessColor = ffxApiGetResourceDX12(hudless, FFX_API_RESOURCE_STATE_COMMON);
            }
            if (!ok(s.api.Configure(&s.effect, &config.header), "configure")) {
                return false;
            }
            s.enabled = enable;
            return true;
        }

        void disable() {
            if (s.enabled) {
                configure(nullptr, false);
            }
        }

        auto start_effect(const streamline_fg::Inputs &in) -> bool {
            if (FAILED(s.chain->GetDesc1(&s.desc))) {
                log::get()->error("FSR FG: cannot read swapchain description");
                s.failed = true;
                return false;
            }
            ffxCreateBackendDX12Desc backend {};
            backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            backend.device      = s.device.Get();
            ffxCreateContextDescFrameGeneration effect {};
            effect.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &backend.header};
            s.inverted    = in.camera.depth_inverted;
            if (s.inverted) {
                effect.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
            }
            effect.displaySize      = {s.desc.Width, s.desc.Height};
            effect.maxRenderSize    = effect.displaySize;
            effect.backBufferFormat = ffxApiGetSurfaceFormatDX12(s.desc.Format);
            if (!ok(s.api.CreateContext(&s.effect, &effect.header, nullptr), "create effect")) {
                return false;
            }
            log::get()->info("FSR FG: {}x{} -> {}x{}, {} depth, HUD-less {}",
                             in.width,
                             in.height,
                             s.desc.Width,
                             s.desc.Height,
                             s.inverted ? "inverted" : "normal",
                             in.hudless != nullptr);
            return true;
        }

        // As in streamline_fg, rows 0, 1 and 3 are scaled camera axes.
        // Clip z = A * clip w + B, so solve for view depth at device z = 0 and 1.
        auto camera_data(const streamline_fg::Camera                     &camera,
                         ffxDispatchDescFrameGenerationPrepare           &prep,
                         ffxDispatchDescFrameGenerationPrepareCameraInfo &info) -> bool {
            const auto &m   = camera.view_proj;
            const auto  dot = [&](int i, int j) {
                return double(m[i]) * m[j] + double(m[i + 1]) * m[j + 1] +
                       double(m[i + 2]) * m[j + 2];
            };
            const double x = std::sqrt(dot(0, 0));
            const double y = std::sqrt(dot(4, 4));
            const double w = dot(12, 12);
            if (!(x > 1e-6 && y > 1e-6 && std::abs(w - 1.0) < 0.01) ||
                !std::all_of(m.begin(), m.end(), [](float v) { return std::isfinite(v); })) {
                return false;
            }
            const double a        = dot(8, 12) / w;
            const double b        = m[11] - a * m[15];
            const auto   distance = [&](double z) {
                const double d = std::abs(z - a) > 1e-9 ? b / (z - a) : 1e6;
                return static_cast<float>(d > 0 && std::isfinite(d) ? d : 1e6);
            };
            prep.cameraNear = distance(0);
            prep.cameraFar  = distance(1);
            if (prep.cameraNear == prep.cameraFar) {
                return false;
            }
            if ((prep.cameraNear > prep.cameraFar) != camera.depth_inverted) {
                std::swap(prep.cameraNear, prep.cameraFar);
            }
            prep.cameraFovAngleVertical = static_cast<float>(2.0 * std::atan(1.0 / y));
            for (int i = 0; i < 3; ++i) {
                info.cameraRight[i]    = static_cast<float>(m[i] / x);
                info.cameraUp[i]       = static_cast<float>(m[4 + i] / y);
                info.cameraForward[i]  = m[12 + i];
                info.cameraPosition[i] = static_cast<float>(
                    -m[3] * m[i] / (x * x) - m[7] * m[4 + i] / (y * y) - m[15] * m[12 + i] / w);
            }
            return true;
        }
    } // namespace

    auto create(IDXGIFactory4               *factory,
                ID3D12CommandQueue          *queue,
                HWND                         window,
                const DXGI_SWAP_CHAIN_DESC1 &desc,
                IDXGISwapChain3            **out) -> bool {
        if (!out || !factory || !queue || !window || s.swap) {
            return false;
        }
        *out = nullptr;
        // Keep the runtime mapped across swapchain recreations.
        static HMODULE module = load();
        if (!module) {
            log::get()->error("FSR FG: cannot load amd_fidelityfx_dx12.dll beside the ASI ({})",
                              GetLastError());
            return false;
        }
        ffxLoadFunctions(&s.api, module);
        if (!s.api.CreateContext || !s.api.DestroyContext || !s.api.Configure || !s.api.Dispatch ||
            !s.api.Query || FAILED(queue->GetDevice(IID_PPV_ARGS(&s.device)))) {
            log::get()->error("FSR FG: missing API exports or D3D12 device");
            return false;
        }
        s.desc                = desc;
        s.fullscreen.Windowed = TRUE;
        ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 swap {};
        swap.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
        swap.swapchain   = &s.chain;
        swap.hwnd        = window;
        swap.desc        = &s.desc;
        swap.fullscreenDesc = &s.fullscreen;
        swap.dxgiFactory    = factory;
        swap.gameQueue      = queue;
        if (!ok(s.api.CreateContext(&s.swap, &swap.header, nullptr), "create swapchain") ||
            !s.chain) {
            if (s.chain) {
                s.chain->Release();
            }
            shutdown();
            return false;
        }
        *out = s.chain;
        log::get()->info("FSR FG: created DX12 swapchain, async compute off");
        return true;
    }

    auto prepare(ID3D12GraphicsCommandList *list, const streamline_fg::Inputs *in, bool generate)
        -> bool {
        if (!s.swap) {
            return false;
        }
        ++s.id;
        ffxDispatchDescFrameGenerationPrepare           prep {};
        ffxDispatchDescFrameGenerationPrepareCameraInfo info {};
        if (!generate || s.failed || !list || !in || !in->depth || !in->motion || !in->width ||
            !in->height || !camera_data(in->camera, prep, info) ||
            (!s.effect && !start_effect(*in)) || in->output_width != s.desc.Width ||
            in->output_height != s.desc.Height || in->width > s.desc.Width ||
            in->height > s.desc.Height || in->camera.depth_inverted != s.inverted) {
            disable();
            return false;
        }
        const auto  now        = Clock::now();
        const float elapsed    = std::chrono::duration<float, std::milli>(now - s.previous).count();
        s.previous             = now;
        s.reset                = !s.enabled || in->camera.reset || elapsed > 250 ||
                                 s.hudless != (in->hudless != nullptr);
        s.hudless              = in->hudless != nullptr;
        info.header.type       = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_CAMERAINFO;
        prep.header            = {FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE, &info.header};
        prep.frameID           = s.id;
        prep.commandList       = list;
        prep.renderSize        = {in->width, in->height};
        prep.jitterOffset      = {in->camera.jitter_x, in->camera.jitter_y};
        prep.motionVectorScale = {1.0F, 1.0F}; // Already in render pixels.
        prep.frameTimeDelta    = s.reset ? 16.67F : std::clamp(elapsed, 1.0F, 250.0F);
        prep.viewSpaceToMetersFactor = 1.0F;
        prep.depth         = ffxApiGetResourceDX12(in->depth, FFX_API_RESOURCE_STATE_COMMON);
        prep.motionVectors = ffxApiGetResourceDX12(in->motion, FFX_API_RESOURCE_STATE_COMMON);
        if (!configure(in->hudless, true)) {
            // A backend may have applied part of the configuration before failing.
            configure(nullptr, false);
        } else if (!ok(s.api.Dispatch(&s.effect, &prep.header), "prepare")) {
            disable();
        }
        return s.enabled && !s.failed;
    }

    void pause() {
        if (!s.swap) {
            return;
        }
        ++s.id;
        disable();
        ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait {};
        wait.header.type =
            FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
        ok(s.api.Dispatch(&s.swap, &wait.header), "wait for presents");
        if (s.effect) {
            ok(s.api.DestroyContext(&s.effect, nullptr), "destroy effect");
            s.effect = nullptr;
        }
        s.enabled = false;
        s.failed  = false;
    }

    void shutdown() {
        if (s.effect) {
            pause();
        }
        if (s.swap) {
            ok(s.api.DestroyContext(&s.swap, nullptr), "destroy swapchain");
        }
        s = {};
    }
} // namespace fsr_fg
