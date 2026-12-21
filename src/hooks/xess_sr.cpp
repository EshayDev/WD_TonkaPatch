#include "hooks/xess_sr.hpp"

#include <bit>
#include <d3d12.h>
#include <string>
#include <xess/xess_d3d12.h>

#include "logger.hpp"

#include "hooks/fsr_sr.hpp"

namespace xess_sr {
    namespace {
        struct Api {
            decltype(&xessD3D12CreateContext) create;
            decltype(&xessD3D12Init)          init;
            decltype(&xessD3D12Execute)       execute;
            decltype(&xessDestroyContext)     destroy;
        };

        auto load() -> Api {
            HMODULE self = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(&load),
                                    &self))
                return {};

            std::wstring path(32768, L'\0');
            const auto   length =
                GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()));
            if (!length || length >= path.size())
                return {};
            path.resize(length);
            path.resize(path.find_last_of(L"\\/") + 1);
            const auto dll = LoadLibraryW((path + L"libxess.dll").c_str());
            if (!dll)
                return {};

            return {
                std::bit_cast<decltype(Api::create)>(GetProcAddress(dll, "xessD3D12CreateContext")),
                std::bit_cast<decltype(Api::init)>(GetProcAddress(dll, "xessD3D12Init")),
                std::bit_cast<decltype(Api::execute)>(GetProcAddress(dll, "xessD3D12Execute")),
                std::bit_cast<decltype(Api::destroy)>(GetProcAddress(dll, "xessDestroyContext"))};
        }

        // Map the bridge's rounded dimensions to the nearest XeSS 1.3+ scale factor.
        auto preset(const fsr_sr::Frame &f) -> xess_quality_settings_t {
            const float scale = static_cast<float>(f.output_width) / static_cast<float>(f.width);
            if (scale < 1.15F)
                return XESS_QUALITY_SETTING_AA;
            if (scale < 1.40F)
                return XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS;
            if (scale < 1.60F)
                return XESS_QUALITY_SETTING_ULTRA_QUALITY;
            if (scale < 1.85F)
                return XESS_QUALITY_SETTING_QUALITY;
            if (scale < 2.15F)
                return XESS_QUALITY_SETTING_BALANCED;
            if (scale < 2.65F)
                return XESS_QUALITY_SETTING_PERFORMANCE;
            return XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
        }

        struct Config {
            ID3D12Device           *device;
            unsigned                width, height;
            xess_quality_settings_t quality;
            unsigned                flags;

            auto operator==(const Config &) const -> bool = default;
        };

        // Never destroy the context under the loader lock.
        xess_context_handle_t context {};
        Config                active {};
        bool                  failed = false;
        bool                  first_dispatch = true;

        auto api() -> const Api & {
            static const Api functions = load();
            return functions;
        }

        auto check(xess_result_t result, const char *operation) -> bool {
            if (result < XESS_RESULT_SUCCESS) {
                log::get()->error("XeSS SR: {} failed ({})", operation, static_cast<int>(result));
                failed = true;
                return false;
            }
            return true;
        }
    } // namespace

    void shutdown() {
        if (context)
            api().destroy(context);
        context = nullptr;
        active  = {};
        failed  = false;
        first_dispatch = true;
    }

    auto ensure_context(const fsr_sr::Frame &f) -> bool {
        unsigned flags = f.hdr ? XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE
                               : XESS_INIT_FLAG_LDR_INPUT_COLOR;
        if (f.inverted)
            flags |= XESS_INIT_FLAG_INVERTED_DEPTH;
        const Config config {f.device, f.output_width, f.output_height, preset(f), flags};
        if (config != active) {
            shutdown();
            active = config;
        }
        if (failed)
            return false;

        const auto &sdk   = api();
        if (!context) {
            if (!sdk.create || !sdk.init || !sdk.execute || !sdk.destroy) {
                log::get()->error("XeSS SR: libxess.dll unavailable or missing exports");
                failed = true;
                return false;
            }
            if (!check(sdk.create(f.device, &context), "context creation")) {
                shutdown();
                return false;
            }
            xess_d3d12_init_params_t init {};
            init.outputResolution = {config.width, config.height};
            init.qualitySetting   = config.quality;
            init.initFlags        = config.flags;
            if (!check(sdk.init(context, &init), "initialization")) {
                shutdown();
                return false;
            }
            log::get()->info("XeSS SR: {}x{} -> {}x{}, preset {}, flags {}",
                             f.width,
                             f.height,
                             config.width,
                             config.height,
                             static_cast<int>(config.quality),
                             config.flags);
        }

        return true;
    }

    auto record(const fsr_sr::Frame &f) -> bool {
        if (!ensure_context(f))
            return false;
        xess_d3d12_execute_params_t params {};
        params.pColorTexture    = f.color;
        params.pVelocityTexture = f.motion;
        params.pDepthTexture    = f.depth;
        params.pOutputTexture   = f.output;
        params.inputWidth       = f.width;
        params.inputHeight      = f.height;
        params.jitterOffsetX    = f.jitter_x;
        params.jitterOffsetY    = f.jitter_y;
        params.exposureScale    = 1.0F;
        params.resetHistory     = first_dispatch || f.reset;
        first_dispatch = false;
        return check(api().execute(context, f.list, &params), "execution");
    }
} // namespace xess_sr
