#include "hooks/fsr_sr.hpp"

#include <cmath>

#include <algorithm>
#include <array>
#include <chrono>
#include <d3d11_4.h>
#include <d3d12.h>
#include <ffx_api/dx12/ffx_api_dx12.h>
#include <ffx_api/ffx_api_loader.h>
#include <ffx_api/ffx_upscale.h>
#include <string>
#include <type_traits>
#include <wrl/client.h>

#include "logger.hpp"

namespace fsr_sr {
    namespace {
        using Microsoft::WRL::ComPtr;
        using Clock = std::chrono::steady_clock;

        struct Texture {
            ComPtr<ID3D11Texture2D> dx11;
            ComPtr<ID3D12Resource>  dx12;
        };

        struct State {
            ComPtr<ID3D11DeviceContext4>                  context;
            ComPtr<ID3D11Device5>                         device11;
            ComPtr<ID3D12Device>                          device;
            ComPtr<ID3D12CommandQueue>                    queue;
            std::array<ComPtr<ID3D12CommandAllocator>, 3> allocators;
            std::array<UINT64, 3>                         busy {};
            size_t                                        next      = 0;
            UINT64                                        submitted = 0;
            ComPtr<ID3D12GraphicsCommandList>             list;
            ComPtr<ID3D11Fence>                           fence11;
            ComPtr<ID3D12Fence>                           fence;
            UINT64                                        serial = 0;
            std::array<Texture, 4>                        textures;
            Record                                        backend  = nullptr;
            bool                                          inverted = false;
            bool                                          hdr      = false;
            ffxFunctions                                  api {};
            ffxContext                                    effect = nullptr;
            unsigned                                      max_width {}, max_height {};
            unsigned                                      output_width {}, output_height {};
            Clock::time_point                             previous {};
        };

        // Release explicitly on the render thread, never under the loader lock.
        State &s = *new State;

        auto check(HRESULT hr, const char *operation) -> bool {
            if (SUCCEEDED(hr))
                return true;
            log::get()->error("DX12 SR: {} failed ({:#x})", operation, static_cast<unsigned>(hr));
            return false;
        }

        template<class T>
        auto share(ID3D12DeviceChild *object, ComPtr<T> &out) -> bool {
            HANDLE handle = nullptr;
            if (!check(s.device->CreateSharedHandle(object, nullptr, GENERIC_ALL, nullptr, &handle),
                       "CreateSharedHandle"))
                return false;
            HRESULT hr;
            if constexpr (std::is_same_v<T, ID3D11Fence>)
                hr = s.device11->OpenSharedFence(handle, IID_PPV_ARGS(&out));
            else
                hr = s.device11->OpenSharedResource1(handle, IID_PPV_ARGS(&out));
            CloseHandle(handle);
            return check(hr, "open shared handle");
        }

        auto initialize(ID3D11DeviceContext *ctx) -> bool {
            static HMODULE       module = LoadLibraryW(L"d3d12.dll");
            static auto          create = module ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(
                                                       GetProcAddress(module, "D3D12CreateDevice"))
                                                 : nullptr;
            ComPtr<ID3D11Device> device;
            ctx->GetDevice(&device);
            ComPtr<IDXGIDevice>                dxgi;
            ComPtr<IDXGIAdapter>               adapter;
            constexpr D3D12_COMMAND_QUEUE_DESC desc {};
            return create &&
                   check(ctx->QueryInterface(IID_PPV_ARGS(&s.context)), "immediate context") &&
                   check(device.As(&s.device11), "D3D11 device") &&
                   check(device.As(&dxgi), "DXGI device") &&
                   check(dxgi->GetAdapter(&adapter), "adapter") &&
                   check(create(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&s.device)),
                         "D3D12CreateDevice") &&
                   check(s.device->CreateCommandQueue(&desc, IID_PPV_ARGS(&s.queue)), "queue") &&
                   check(s.device->CreateCommandAllocator(desc.Type,
                                                          IID_PPV_ARGS(&s.allocators[0])),
                         "allocator") &&
                   check(s.device->CreateCommandList(0,
                                                     desc.Type,
                                                     s.allocators[0].Get(),
                                                     nullptr,
                                                     IID_PPV_ARGS(&s.list)),
                         "command list") &&
                   check(s.list->Close(), "close") &&
                   check(s.device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&s.fence)),
                         "fence") &&
                   share(s.fence.Get(), s.fence11);
        }

        // Keep the cross-API dependency on the GPU. Only block the CPU to
        // recycle a busy allocator or to retire resources on a context change.
        auto retire(UINT64 value) -> bool {
            if (!value)
                return true;
            if (s.fence->GetCompletedValue() < value &&
                !check(s.fence->SetEventOnCompletion(value, nullptr), "retire command list"))
                return false;
            return s.fence->GetCompletedValue() != UINT64_MAX;
        }

        auto prepare(const std::array<ID3D11Texture2D *, 4> &sources,
                     const Inputs                           &in,
                     Record                                  backend,
                     Frame                                  &frame) -> bool {
            std::array<D3D11_TEXTURE2D_DESC, 4> desc {};
            bool changed = s.backend != backend || s.inverted != in.inverted || s.hdr != in.hdr;
            for (size_t i = 0; i < sources.size(); ++i) {
                if (!sources[i])
                    return false;
                auto &d = desc[i];
                sources[i]->GetDesc(&d);
                if (d.SampleDesc.Count != 1 || d.ArraySize != 1 || d.MipLevels != 1 ||
                    (i < 3 && (d.Width != desc[0].Width || d.Height != desc[0].Height)))
                    return false;
                auto &tex = s.textures[i];
                if (tex.dx12) {
                    const auto old = tex.dx12->GetDesc();
                    if (old.Width == d.Width && old.Height == d.Height && old.Format == d.Format)
                        continue;
                }
                changed = true;
                if (!retire(s.submitted))
                    return false;
                tex = {};
                D3D12_HEAP_PROPERTIES heap {};
                heap.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC resource {};
                resource.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                resource.Width            = d.Width;
                resource.Height           = d.Height;
                resource.DepthOrArraySize = resource.MipLevels = 1;
                resource.Format                                = d.Format;
                resource.SampleDesc.Count                      = 1;
                // D3D11 shared textures must be render-target capable even for copy-only use.
                resource.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
                                 D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                if (i == 3)
                    resource.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                if (!check(s.device->CreateCommittedResource(&heap,
                                                             D3D12_HEAP_FLAG_SHARED,
                                                             &resource,
                                                             D3D12_RESOURCE_STATE_COMMON,
                                                             nullptr,
                                                             IID_PPV_ARGS(&tex.dx12)),
                           "shared texture") ||
                    !share(tex.dx12.Get(), tex.dx11))
                    return false;
            }
            if (changed) {
                if (!retire(s.submitted))
                    return false;
                // First use also creates all four shared textures. Keep the
                // warmed context if the real scene fits its render bounds.
                if (s.effect && (s.submitted || backend || s.inverted != in.inverted ||
                                 s.hdr != in.hdr || desc[0].Width > s.max_width ||
                                 desc[0].Height > s.max_height || desc[3].Width != s.output_width ||
                                 desc[3].Height != s.output_height)) {
                    s.api.DestroyContext(&s.effect, nullptr);
                    s.effect = nullptr;
                }
                s.backend  = backend;
                s.inverted = in.inverted;
                s.hdr      = in.hdr;
            }
            frame = {s.device.Get(),
                     s.list.Get(),
                     s.textures[0].dx12.Get(),
                     s.textures[1].dx12.Get(),
                     s.textures[2].dx12.Get(),
                     s.textures[3].dx12.Get(),
                     desc[0].Width,
                     desc[0].Height,
                     desc[3].Width,
                     desc[3].Height,
                     in.jitter_x,
                     in.jitter_y,
                     in.reset || changed,
                     in.inverted,
                     in.hdr};
            return true;
        }

        auto load() -> HMODULE {
            HMODULE self = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(&load),
                                    &self))
                return nullptr;
            std::wstring path(32768, L'\0');
            const auto   length =
                GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()));
            if (!length || length >= path.size())
                return nullptr;
            path.resize(length);
            path.resize(path.find_last_of(L"\\/") + 1);
            return LoadLibraryW((path + L"amd_fidelityfx_dx12.dll").c_str());
        }

        auto create_effect(const Frame &f) -> bool {
            static HMODULE module = load();
            if (module)
                ffxLoadFunctions(&s.api, module);
            if (!s.api.CreateContext || !s.api.DestroyContext || !s.api.Dispatch) {
                log::get()->error("FSR SR: missing FidelityFX runtime or exports");
                return false;
            }
            ffxCreateBackendDX12Desc backend {};
            backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            backend.device      = f.device;
            ffxCreateContextDescUpscale desc {};
            desc.header         = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &backend.header};
            desc.maxRenderSize  = {f.width, f.height};
            desc.maxUpscaleSize = {f.output_width, f.output_height};
            desc.flags          = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
            if (f.hdr)
                desc.flags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
            if (f.inverted)
                desc.flags |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
            const auto result = s.api.CreateContext(&s.effect, &desc.header, nullptr);
            if (result != FFX_API_RETURN_OK) {
                log::get()->error("FSR SR: context creation failed ({})", result);
                return false;
            }
            s.max_width = f.width;
            s.max_height = f.height;
            s.output_width = f.output_width;
            s.output_height = f.output_height;
            log::get()->info("FSR SR: max {}x{} -> {}x{}, inverted {}, HDR {}",
                             f.width,
                             f.height,
                             f.output_width,
                             f.output_height,
                             f.inverted,
                             f.hdr);
            return true;
        }

        void camera(ffxDispatchDescUpscale &d, const float *m) {
            d.cameraNear             = 0.1F;
            d.cameraFar              = 10000.F;
            d.cameraFovAngleVertical = 1.F;
            if (m) {
                // As in fsr_fg: clip z = a * clip w + b. Solve for the two depth endpoints.
                const auto dot = [m](int i, int j) {
                    return double(m[i]) * m[j] + double(m[i + 1]) * m[j + 1] +
                           double(m[i + 2]) * m[j + 2];
                };
                const double w = dot(12, 12);
                const double y = std::sqrt(dot(4, 4));
                if (std::abs(w - 1.) < .01 && y > 1e-6 && std::isfinite(y)) {
                    d.cameraFovAngleVertical = static_cast<float>(2. * std::atan(1. / y));
                    const double a           = dot(8, 12) / w;
                    const double b           = m[11] - a * m[15];
                    const auto   distance    = [=](double z) {
                        const double v = std::abs(z - a) > 1e-9 ? b / (z - a) : 1e6;
                        return static_cast<float>(v > 0 && std::isfinite(v) ? v : 1e6);
                    };
                    if (distance(0) != distance(1)) {
                        d.cameraNear = distance(0);
                        d.cameraFar  = distance(1);
                    }
                }
            }
            if ((d.cameraNear > d.cameraFar) != s.inverted)
                std::swap(d.cameraNear, d.cameraFar);
        }

        auto dispatch(const Frame &f, const float *matrix) -> bool {
            if (!s.effect && !create_effect(f))
                return false;
            ffxDispatchDescUpscale d {};
            d.header.type   = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
            d.commandList   = f.list;
            d.color         = ffxApiGetResourceDX12(f.color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            d.depth         = ffxApiGetResourceDX12(f.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            d.motionVectors = ffxApiGetResourceDX12(f.motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            d.output     = ffxApiGetResourceDX12(f.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
            d.renderSize = {f.width, f.height};
            d.upscaleSize       = {f.output_width, f.output_height};
            d.jitterOffset      = {f.jitter_x, f.jitter_y};
            d.motionVectorScale = {1.F, 1.F};
            d.reset             = f.reset;
            d.preExposure = d.viewSpaceToMetersFactor = 1.F;
            const auto now                            = Clock::now();
            d.frameTimeDelta =
                f.reset
                    ? 16.67F
                    : std::clamp(std::chrono::duration<float, std::milli>(now - s.previous).count(),
                                 0.1F,
                                 1000.F);
            s.previous = now;
            camera(d, matrix);
            const auto result = s.api.Dispatch(&s.effect, &d.header);
            if (result == FFX_API_RETURN_OK)
                return true;
            log::get()->error("FSR SR: dispatch failed ({})", result);
            return false;
        }

        void transition(bool enter) {
            D3D12_RESOURCE_BARRIER barriers[4] {};
            for (UINT i = 0; i < 4; ++i) {
                auto &b       = barriers[i].Transition;
                b.pResource   = s.textures[i].dx12.Get();
                b.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                b.StateAfter  = i == 3 ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                                       : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                if (!enter)
                    std::swap(b.StateBefore, b.StateAfter);
            }
            s.list->ResourceBarrier(4, barriers);
        }
    } // namespace

    void shutdown() {
        retire(s.submitted);
        if (s.effect)
            s.api.DestroyContext(&s.effect, nullptr);
        s = {};
    }

    void warmup(ID3D11DeviceContext *ctx, Frame sizes, Record init) {
        if (s.context)
            return;
        const auto start = Clock::now();
        if (initialize(ctx)) {
            sizes.device = s.device.Get();
            s.inverted = sizes.inverted;
            s.hdr = sizes.hdr;
            if (init ? init(sizes) : create_effect(sizes)) {
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
                log::get()->info("DX12 SR: menu warmup complete ({} ms)", ms.count());
                return;
            }
        }
        shutdown();
        log::get()->warn("DX12 SR: menu warmup failed, retrying with scene inputs");
    }

    auto evaluate(ID3D11DeviceContext *ctx, const Inputs &in, Record record) -> bool {
        if (!ctx || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
            return false;
        const auto fail = [] {
            shutdown();
            return false;
        };
        if (s.context.Get() != ctx) {
            shutdown();
            if (!initialize(ctx))
                return fail();
        }
        const std::array sources {in.color, in.depth, in.motion, in.output};
        Frame            frame {};
        auto            &allocator = s.allocators[s.next];
        if (!allocator && !check(s.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                                  IID_PPV_ARGS(&allocator)),
                                 "allocator"))
            return fail();
        if (!prepare(sources, in, record, frame) || !retire(s.busy[s.next]) ||
            !check(allocator->Reset(), "allocator reset") ||
            !check(s.list->Reset(allocator.Get(), nullptr), "list reset"))
            return fail();
        transition(true);
        if (!(record ? record(frame) : dispatch(frame, in.view_proj)))
            return fail();
        transition(false);
        if (!check(s.list->Close(), "list close"))
            return fail();

        // One ordered timeline: D3D11 copies -> D3D12 dispatch -> D3D11 copy back.
        for (size_t i = 0; i < 3; ++i)
            ctx->CopyResource(s.textures[i].dx11.Get(), sources[i]);
        if (!check(s.context->Signal(s.fence11.Get(), ++s.serial), "input signal"))
            return fail();
        ctx->Flush();
        if (!check(s.queue->Wait(s.fence.Get(), s.serial), "input wait"))
            return fail();
        ID3D12CommandList *lists[] = {s.list.Get()};
        s.queue->ExecuteCommandLists(1, lists);
        if (!check(s.queue->Signal(s.fence.Get(), ++s.serial), "output signal"))
            return fail();
        s.submitted = s.busy[s.next] = s.serial;
        s.next                       = (s.next + 1) % s.allocators.size();
        if (!check(s.context->Wait(s.fence11.Get(), s.serial), "output wait"))
            return fail();
        ctx->CopyResource(in.output, s.textures[3].dx11.Get());
        return true;
    }
} // namespace fsr_sr
