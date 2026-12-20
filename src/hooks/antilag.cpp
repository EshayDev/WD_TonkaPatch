#include "hooks/antilag.hpp"

#include <atomic>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <ffx_antilag2_dx12.h>
#include <mutex>
#include <shared_mutex>
#include <wrl/client.h>

#include "logger.hpp"

namespace antilag {
    namespace {
        namespace sdk = AMD::AntiLag2DX12;
        using Microsoft::WRL::ComPtr;

        // Only the input thread updates SDK settings. Let the render thread submit
        // its marker during the driver's input delay, but exclude device teardown.
        std::shared_mutex lifetime;
        sdk::Context      context {};
        std::atomic_bool  ready = false;

        auto is_radeon(ID3D12Device *device) -> bool {
            ComPtr<IDXGIFactory4> factory;
            ComPtr<IDXGIAdapter1> adapter;
            DXGI_ADAPTER_DESC1    desc {};
            return device && SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
                   SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(),
                                                        IID_PPV_ARGS(&adapter))) &&
                   SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == 0x1002 &&
                   !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
        }

        void check(HRESULT hr) {
            if (FAILED(hr) && ready.exchange(false)) {
                log::get()->warn("Radeon Anti-Lag 2 disabled (HRESULT 0x{:08X})", unsigned(hr));
            }
        }
    } // namespace

    auto init(ID3D12Device *device) -> bool {
        std::unique_lock lock(lifetime);
        ready = false;
        sdk::DeInitialize(&context);
        if (!is_radeon(device)) {
            return false;
        }

        const auto hr = sdk::Initialize(&context, device);
        if (hr != S_OK) {
            log::get()->info("Radeon Anti-Lag 2 unavailable (HRESULT 0x{:08X})", unsigned(hr));
            return false;
        }
        ready = true;
        log::get()->info("Radeon Anti-Lag 2 initialized");
        return true;
    }

    void shutdown() {
        std::unique_lock lock(lifetime);
        ready = false;
        sdk::DeInitialize(&context);
    }

    void before_input(bool enabled) {
        if (!ready) {
            return;
        }
        std::shared_lock lock(lifetime);
        if (ready) {
            check(sdk::Update(&context, enabled, 0));
        }
    }

    void mark_end_of_frame_rendering(IDXGISwapChain *chain) {
        if (!ready) {
            return;
        }
        std::shared_lock lock(lifetime);
        if (ready) {
            // FSR 3.1.1+ reads this SDK-defined payload each Present to tag
            // real and interpolated frames on its own presentation thread.
            static constexpr GUID key {0x5083ae5b, 0x8070, 0x4fca,
                                       {0x8e, 0xe5, 0x35, 0x82, 0xdd, 0x36, 0x7d, 0x13}};
            struct AntiLag2Data {
                sdk::Context *context;
                bool          enabled;
            };
            const AntiLag2Data data {&context, true};
            const auto hr = chain->SetPrivateData(key, sizeof(data), &data);
            if (FAILED(hr)) {
                check(hr);
                return;
            }
            check(sdk::MarkEndOfFrameRendering(&context));
        }
    }
} // namespace antilag
