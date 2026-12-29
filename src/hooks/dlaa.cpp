#include "hooks/dlaa.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <algorithm>
#include <array>
#include <atomic>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <filesystem>
#include <format>
#include <intrin.h>
#include <mutex>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <wrl/client.h>

#include <Windows.h>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp" // IWYU pragma: keep

#include "hooks/fsr_sr.hpp"
#ifdef WD_DXR_LAB
#include "hooks/dxr_probe.hpp"
#include "hooks/dxr_vehicle_stream.hpp"
#include "hooks/dxr_mask_trace.hpp"
#include "hooks/dxr_contact.hpp"
#include "mem/signatures.hpp"
#endif
#include "hooks/hbao_jitter.hpp"
#include "hooks/hooks.hpp"
#include "hooks/proxy_present.hpp"
#include "hooks/xess_sr.hpp"
#include "mem/hook.hpp"
#include "mem/inline_hook.hpp"
#include "win32/pe.hpp"

// Schedule a standalone resolve job or replace TxaaResolveDX when TXAA is
// selected. Native AA runs here; Super Resolution takes depth and motion
// here and consumes colour at the output scaling draw.
//
//   1. resolve the game's 2x/4x MSAA HDR colour into a single-sample texture,
//   2. copy the depth TXAA is given into a single-sample R32 texture,
//   3. build per-pixel camera motion vectors from that depth and the two
//      camera matrices TXAA is given (current / previous view-projection,
//      filled by sub_7FFBFDE08C30) and the velocity G-buffer,
//   4. run DLSS into a UAV texture and copy the result into TXAA's target.
//
// The game does not jitter its camera (TXAA 1 does not need it); a hook in
// the camera update adds a Halton(2,3) sub-pixel offset to the main view's
// projection, which the resolve reads back from the matrix it is given.
//
// The compute state is saved and restored around the work. Any
// failure disables the override until the selection changes.

namespace hooks {
    namespace {
        using Tag = game::DlaaHook;
        using Microsoft::WRL::ComPtr;

        using CloseFn = void (*)(void *);

        struct Mode {
            float                       factor;
            NVSDK_NGX_PerfQuality_Value quality;
            const char                 *hint;
        };
        constexpr auto settings(DlssMode mode) -> Mode {
            switch (mode) {
                case DlssMode::quality:
                    return {1.5F,
                            NVSDK_NGX_PerfQuality_Value_MaxQuality,
                            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality};
                case DlssMode::balanced:
                    return {1.0F / 0.58F,
                            NVSDK_NGX_PerfQuality_Value_Balanced,
                            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced};
                case DlssMode::performance:
                    return {2.0F,
                            NVSDK_NGX_PerfQuality_Value_MaxPerf,
                            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance};
                case DlssMode::ultra_performance:
                    return {3.0F,
                            NVSDK_NGX_PerfQuality_Value_UltraPerformance,
                            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance};
                default:
                    return {1.0F,
                            NVSDK_NGX_PerfQuality_Value_DLAA,
                            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA};
            }
        }
        // The watcher publishes one coherent selection. Only the render thread
        // changes provider resources and g_mode/g_method, under g_mutex.
        struct Selection {
            Upscaler method;
            DlssMode mode;
            bool operator==(const Selection &) const = default;
        };
        std::atomic<Selection>     g_requested {};
        std::atomic<Selection>     g_applied {};
        Mode                       g_mode = settings(DlssMode::native);
        Upscaler                   g_method = Upscaler::off;
        std::array<float, 16>      g_sr_camera {};
        bool                       g_sr_inverted = false;

        auto d3d12_sr() -> bool {
            return g_method == Upscaler::fsr || g_method == Upscaler::xess;
        }

        auto standalone_fg() -> bool {
            const early::FrameGeneration fg = early::flip_model_state().frame_generation;
            return fg == early::FrameGeneration::fsr || fg == early::FrameGeneration::xess;
        }

        auto sr_factor(Selection selection) -> float {
            const auto [method, mode] = selection;
            if (method == Upscaler::xess) {
                switch (mode) {
                    case DlssMode::ultra_quality_plus:
                        return 1.3F;
                    case DlssMode::ultra_quality:
                        return 1.5F;
                    case DlssMode::quality:
                        return 1.7F;
                    case DlssMode::balanced:
                        return 2.0F;
                    case DlssMode::performance:
                        return 2.3F;
                    default:
                        break;
                }
            }
            if (method == Upscaler::fsr && mode == DlssMode::balanced)
                return 1.7F;
            return settings(mode).factor;
        }
        mem::MidHook               g_density_hook;
        std::atomic<std::uint64_t> g_display {};
        std::atomic<bool>          g_scene_active {};
        unsigned                   g_camera_changes = 0; // under g_mutex

        // Identifies this integration to NGX (custom engine, no NVIDIA app ID).
        constexpr const char *kNgxProjectId = "8b1e4c27-3f5a-4d90-a6c2-7e19d04b5f38";

        constexpr std::string_view kShaderSource = R"hlsl(
Texture2D<float>    g_depth    : register(t0);
Texture2DMS<float>  g_depth_ms : register(t1);
Texture2D<float2>   g_vel      : register(t2);
Texture2DMS<float2> g_vel_ms   : register(t3);
Texture2D<float4> g_scene : register(t4);
RWTexture2D<float4> g_color : register(u2);
RWTexture2D<float2> g_mv       : register(u0);
RWTexture2D<float>  g_depth_out : register(u1);

cbuffer Params : register(b0) {
    row_major float4x4 g_reproj; // current NDC -> previous clip
    float2 g_size;
    float  g_depth_scale;
    float  g_depth_bias;
    float2 g_jitter_delta; // this frame's jitter minus the previous one, px
    uint   g_vel_mode;     // 0 none, 1 single-sample, 2 MSAA (sample 0)
    uint   g_pad;
};

[numthreads(8, 8, 1)]
void cs_color(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    g_scene.GetDimensions(w, h);
    if (id.x < w && id.y < h) g_color[id.xy] = g_scene[id.xy];
}

// The final game shader samples through an sRGB view, but FireUi can blend
// through a plain UNORM view. Recreate that pair on the display-sized image.
[numthreads(8, 8, 1)]
void cs_composite(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    g_scene.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    float4 c = saturate(g_scene[id.xy]);
    float3 rgb = c.rgb <= 0.0031308 ? 12.92 * c.rgb : 1.055 * pow(c.rgb, 1.0 / 2.4) - 0.055;
    g_color[id.xy] = float4(rgb, c.a);
}

[numthreads(8, 8, 1)]
void cs_motion(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= (uint2)g_size)) {
        return;
    }
    float  d   = g_depth.Load(int3(id.xy, 0));
    float2 uv  = (id.xy + 0.5) / g_size;
    float4 cur = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d * g_depth_scale + g_depth_bias, 1.0);
    float4 prev = mul(g_reproj, cur);
    float2 prev_ndc = prev.xy / prev.w;
    float2 prev_uv  = float2(prev_ndc.x * 0.5 + 0.5, 0.5 - prev_ndc.y * 0.5);
    float2 mv = (prev_uv - uv) * g_size;
    // Dynamic objects (vehicles, people) write their own screen motion into
    // the game's velocity G-buffer target: current - previous UV, from the
    // jittered matrices. Static pixels hold the clear value (0, -1).
    if (g_vel_mode != 0) {
        float2 v = g_vel_mode == 1 ? g_vel.Load(int3(id.xy, 0)) : g_vel_ms.Load(int2(id.xy), 0);
        if (v.y > -0.999) {
            mv = g_jitter_delta - v * g_size;
        }
    }
    g_mv[id.xy] = mv;
}

// Depth (any readable depth format) into R32_FLOAT, single-sample source.
[numthreads(8, 8, 1)]
void cs_depth(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= (uint2)g_size)) {
        return;
    }
    g_depth_out[id.xy] = g_depth.Load(int3(id.xy, 0));
}

// Same from an MSAA depth buffer: sample 0.
[numthreads(8, 8, 1)]
void cs_depth_ms(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= (uint2)g_size)) {
        return;
    }
    g_depth_out[id.xy] = g_depth_ms.Load(int2(id.xy), 0);
}
)hlsl";

        struct alignas(16) Constants {
            std::array<float, 16> reproj {};
            std::array<float, 2>  size {};
            float                 depth_scale {};
            float                 depth_bias {};
            std::array<float, 2>  jitter_delta {};
            std::uint32_t         vel_mode = 0;
            std::uint32_t         pad      = 0;
        };
        static_assert(sizeof(Constants) == 96);

        struct DeviceObjects {
            ComPtr<ID3D11Device> device;

            ComPtr<ID3D11ComputeShader> cs_motion;
            ComPtr<ID3D11ComputeShader> cs_color;
            ComPtr<ID3D11ComputeShader> cs_composite;
            ComPtr<ID3D11ComputeShader> cs_depth;
            ComPtr<ID3D11ComputeShader> cs_depth_ms;
            ComPtr<ID3D11Buffer>        constants;
            NVSDK_NGX_Parameter        *ngx_params = nullptr;
            bool                        ngx_init   = false;
            bool                        ngx_available = false;
        };

        struct SizedObjects {
#ifdef WD_DXR_LAB
            dxr_lab::NativeSun sun;
            dxr_lab::MaskTrace maskTrace;
            dxr_lab::DirectCasters shadows;
            dxr_lab::GeometryProbe geometry;
            dxr_lab::VehicleStream vehicles;
            bool vehicleFailed {};
#endif
            UINT                              width        = 0;
            UINT                              height       = 0;
            UINT                              target_w     = 0;
            UINT                              target_h     = 0;
            ComPtr<ID3D11UnorderedAccessView> color_uav;
            ComPtr<ID3D11ShaderResourceView>  out_srv;
            ComPtr<ID3D11RenderTargetView>    hud_target;
            ComPtr<ID3D11RenderTargetView>    hud_srgb;
            ComPtr<ID3D11ShaderResourceView>  composite_srv;
            ComPtr<ID3D11UnorderedAccessView> composite_uav;
            ComPtr<ID3D11DepthStencilView>    hud_depth;
            std::array<ComPtr<ID3D11Buffer>, 2> mask_buffers;
            std::array<ComPtr<ID3D11Buffer>, 2> mask_scratch;
            ComPtr<ID3D11ShaderResourceView>  scene_srv;
            ComPtr<ID3D11Resource>            scene;
            ComPtr<ID3D11Texture2D>           before_ui;
            ComPtr<ID3D11ShaderResourceView>  before_ui_srv;
            DXGI_FORMAT                       color_format = DXGI_FORMAT_UNKNOWN;
            DXGI_FORMAT                       out_format   = DXGI_FORMAT_UNKNOWN;
            ComPtr<ID3D11Texture2D>           color;
            ComPtr<ID3D11Texture2D>           mv;
            ComPtr<ID3D11UnorderedAccessView> mv_uav;
            ComPtr<ID3D11Texture2D>           out;
            ComPtr<ID3D11Texture2D>           depth; // R32_FLOAT copy of TXAA's depth
            ComPtr<ID3D11ShaderResourceView>  depth_srv;
            ComPtr<ID3D11UnorderedAccessView> depth_uav;
        };

        struct Feature {
            NVSDK_NGX_Handle *handle         = nullptr;
            int               preset         = -1;
            bool              depth_inverted = false;
        };

        safetyhook::InlineHook g_resolve;
        safetyhook::InlineHook g_close;
        HMODULE                g_txaa = nullptr;
        HMODULE                g_self = nullptr;

        std::mutex    g_mutex;
        DeviceObjects g_dev;
        SizedObjects  g_sized;
        Feature       g_feature;

        std::array<float, 16> g_last_current {};
        bool                  g_have_last       = false;
        bool                  g_announced       = false;
        bool                  g_described       = false; // inputs logged once
        bool                  g_matrices_logged = false;
        bool                  g_small_logged    = false;
        // Last time the main view (the size DLAA runs at) was resolved, and the
        // last side-view size logged.
        ULONGLONG             g_main_seen_ms    = 0;
        std::pair<UINT, UINT> g_side_logged {};
        constexpr ULONGLONG   kMainViewGraceMs  = 1000;
        constexpr UINT        kMinDlaaSize      = 256; // smaller resolves stay with TXAA
        int                   g_auto_inverted   = -1;  // depth direction read from the matrix
        std::atomic<bool>     g_failed {false};
        // A failed DLSS capability check must not disable standalone FG.
        std::atomic<bool> g_ngx_failed {false};

        // OutputScalingFactor is read only on the display branch, not for
        // render-to-texture cameras. Keep the profile and the UI size intact.
        struct SceneDensity {
            static constexpr std::string_view name = "DlssSceneDensity";
            static void                       operator()(mem::Registers &r) {
                const auto selection = g_requested.load();
                if (selection.method == Upscaler::off || selection.mode == DlssMode::native ||
                    g_failed.load() || selection != g_applied.load())
                    return;
                const float factor = sr_factor(selection);
                const auto w = *reinterpret_cast<const UINT *>(r.rbp + 0x80);
                const auto h = *reinterpret_cast<const UINT *>(r.rbp + 0x90);
                if (w < kMinDlaaSize * factor || h < kMinDlaaSize * factor)
                    return;
                g_display.store((static_cast<std::uint64_t>(w) << 32) | h);
                r.xmm0.f32[0] = g_scene_active.load() ? factor : 1.0F;
            }
        };

        auto hr_str(HRESULT hr) -> std::string {
            return std::format("0x{:08X}", static_cast<std::uint32_t>(hr));
        }

        // Velocity is the fourth G-buffer target (format 29, key 0x377F6575),
        // at frame+280 (sub_7FFBFDE8A3E0 near 0x7FFBFDE8BCD9). Motion blur
        // (VELOCITY_FROM_GBUFFER) and DeferredFXAntialias read it. frame+40
        // is TXAA's depth; both are engine handles: *handle = texture object,
        // whose +24 is its SRV (see sub_7FFBFDE172C0).
        std::atomic<void *> g_velocity_handle {nullptr};
        std::atomic<void *> g_depth_handle {nullptr};
        mem::MidHook        g_velocity_gate;
#ifdef WD_DXR_LAB
        mem::MidHook g_light_data;
        struct CaptureSun {
            static constexpr std::string_view name = "DxrDirectionalLight";
            static void operator()(mem::Registers &r) {
                dxr_lab::game_light.capture(r.r9, r.r8);
            }
        };
#endif

        auto wants_scene_resolve(Selection selection, bool changing) -> bool {
            return selection.method != Upscaler::off && (!g_failed.load() || changing);
        }

        struct VelocityGate {
            static constexpr std::string_view name = "VelocityGate";
            static void operator()(mem::Registers &r) {
                // Motion blur and other native users already branch to the true store.
                // The final TXAA comparison feeds MOV local,0; JNE skip; MOV local,1.
                // Set ZF for this decision only, so allocation and pass setup agree.
                constexpr auto zero_flag = std::uintptr_t {1} << 6;
                if ((r.rflags & zero_flag) || !hooks::registry().config<Tag>().object_motion.get())
                    return;
                const auto selection = g_requested.load();
                if (wants_scene_resolve(selection, selection != g_applied.load()) ||
                    proxy_present::wants_inputs())
                    r.rflags |= zero_flag;
            }
        };

        bool                g_velocity_logged = false;
        std::uint32_t       g_vel_mode_logged = 0xFFFFFFFFU;
        bool                g_dump_key_down   = false;
        int                 g_dump_index      = 0;

        auto read_engine_srv(void *handle) -> ID3D11ShaderResourceView * {
            __try {
                auto *obj = *static_cast<std::byte **>(handle);
                if (obj == nullptr) {
                    return nullptr;
                }
                return *reinterpret_cast<ID3D11ShaderResourceView **>(obj + 24);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }

        // Unlike the depth handle, frame+32 points at the render target
        // wrapper. The TXAA executor reads wrapper->texture->srv (+0, +24).
        auto scene_srv(void *wrapper) -> ID3D11ShaderResourceView * {
            __try {
                return read_engine_srv(*static_cast<void **>(wrapper));
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }

        auto probe_srv(ID3D11ShaderResourceView *srv, D3D11_SHADER_RESOURCE_VIEW_DESC *desc)
            -> bool {
            __try {
                srv->GetDesc(desc);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        // NVSDK_NGX_FAILED compares an unsigned mask against the enum.
        auto ngx_failed(NVSDK_NGX_Result r) -> bool {
            return (static_cast<std::uint32_t>(r) & 0xFFF00000U) ==
                   static_cast<std::uint32_t>(NVSDK_NGX_Result_Fail);
        }

        auto ngx_str(NVSDK_NGX_Result r) -> std::string {
            return std::format("0x{:08X}", static_cast<std::uint32_t>(r));
        }

        void NVSDK_CONV ngx_log(const char *message,
                                NVSDK_NGX_Logging_Level /*level*/,
                                NVSDK_NGX_Feature /*source*/) {
            std::string_view sv = message != nullptr ? message : "";
            while (!sv.empty() && (sv.back() == '\n' || sv.back() == '\r')) {
                sv.remove_suffix(1);
            }
            if (!sv.empty()) {
                log::get()->debug("NGX: {}", sv);
            }
        }

        // Keep the native renderer until the next selection.
        auto fail(std::string_view what) -> bool {
            log::get()->error("Upscaling: {}; reverting to the game's renderer", what);
            g_ngx_failed.store(false);
            g_failed.store(true, std::memory_order_relaxed);
            return false;
        }

        // ---- 4x4 matrices, m[row * 4 + col], clip = M * v -------------------

        using Mat4 = std::array<double, 16>;

        auto to_mat(const float *m) -> Mat4 {
            Mat4 r {};
            for (std::size_t i = 0; i < 16; ++i) {
                r.at(i) = static_cast<double>(
                    m[i]); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
            }
            return r;
        }

        auto mul(const Mat4 &a, const Mat4 &b) -> Mat4 {
            Mat4 r {};
            for (std::size_t row = 0; row < 4; ++row) {
                for (std::size_t col = 0; col < 4; ++col) {
                    double s = 0.0;
                    for (std::size_t k = 0; k < 4; ++k) {
                        s += a.at(row * 4 + k) * b.at(k * 4 + col);
                    }
                    r.at(row * 4 + col) = s;
                }
            }
            return r;
        }

        auto invert(const Mat4 &m, Mat4 &out) -> bool {
            Mat4 inv {};
            inv[0]  = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] +
                      m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
            inv[4]  = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] -
                      m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
            inv[8]  = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] +
                      m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
            inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] -
                      m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
            inv[1]  = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] -
                      m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
            inv[5]  = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] +
                      m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
            inv[9]  = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] -
                      m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
            inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] +
                      m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
            inv[2]  = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] +
                      m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
            inv[6]  = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] -
                      m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
            inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] +
                      m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
            inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] -
                      m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
            inv[3]  = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] -
                      m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
            inv[7]  = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] +
                      m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
            inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] -
                      m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
            inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] +
                      m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];

            const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
            if (det == 0.0 || det != det) {
                return false;
            }
            for (auto &v : inv) {
                v /= det;
            }
            out = inv;
            return true;
        }

        // NDC depth far away along the view direction: about 0 with a reversed
        // depth buffer, about 1 with a normal one. Row 3 of a view-projection
        // is the camera's forward axis (w = view-space depth).
        auto far_depth(const float *m) -> double {
            const double fx = m[12];
            const double fy = m[13];
            const double fz = m[14];
            const double w  = (fx * fx) + (fy * fy) + (fz * fz);
            if (w <= 0.0) {
                return -1.0;
            }
            return ((m[8] * fx) + (m[9] * fy) + (m[10] * fz)) / w; // NOLINT
        }

        // ---- sub-pixel jitter (phase 2) ---------------------------------------
        //
        // The engine renders without jitter. The camera update (sub_7FFBFDF30D60)
        // builds a perspective camera's projection with sub_7FFBFDF128D0 and then
        // derives everything else from it: the inverse projection, the
        // view-projection (camera + 0x160, which becomes TXAA's current matrix)
        // and its inverse. A mid-function hook right after that call adds the
        // frame's offset to P[2][0] / P[2][1] (row-vector, w = -z), so every
        // matrix the game derives is jittered consistently.
        //
        // Cameras are matched to the main view by aspect ratio (the resolve's
        // size), within the renderer's camera setup only. Square shadow/probe
        // cameras and cameras built for gameplay/UI queries are left alone.
        //
        // The resolve does not need to know which offset was used for the
        // frame it gets (the camera update can run a frame ahead on another
        // thread): it reads it back from the matrix. In clip = M * v form,
        // jitter turns row0 into row0 + ox * row3, and the unjittered row0 is
        // perpendicular to row3 in xyz (the view's x and z axes, scaled), so
        // ox = dot3(row0, row3) / dot3(row3, row3); same for y.

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
#pragma clang diagnostic ignored "-Wglobal-constructors"
        mem::MidHook           g_proj_hook;
        mem::MidHook           g_scene_build_hook;
        safetyhook::InlineHook g_scene_camera_hook;
#pragma clang diagnostic pop

        // Setup builds two render cameras. Its first copy (+2000 in viewdata)
        // feeds FireUi pass 5/261; the second (+1024 and +3952 history) feeds
        // the scene/TXAA. Only the second camera may receive jitter.
        // TLS and exact pointer matching exclude other threads/camera queries.
        thread_local bool           g_building_scene_camera = false;
        thread_local std::uintptr_t g_scene_jitter_camera   = 0;

        auto detour_scene_camera_setup(void *renderer, void *view) -> std::uintptr_t {
            struct SceneCameraScope {
                bool           previous        = std::exchange(g_building_scene_camera, true);
                std::uintptr_t previous_camera = std::exchange(g_scene_jitter_camera, 0);
                ~SceneCameraScope() {
                    g_scene_jitter_camera   = previous_camera;
                    g_building_scene_camera = previous;
                }
            } scope;
            return g_scene_camera_hook.unsafe_call<std::uintptr_t>(renderer, view);
        }

        struct SelectSceneCamera {
            [[maybe_unused]] static constexpr std::string_view name = "DlaaSceneCamera";

            // Before the second call to sub_7FFBFDDE1110 in setup: rdx is
            // its camera output, subsequently copied to viewdata +1024/+3952.
            [[maybe_unused]] static void operator()(mem::Registers &regs) {
                if (g_building_scene_camera) {
                    g_scene_jitter_camera = regs.rdx;
                }
            }
        };

        std::atomic<std::uint32_t> g_resolve_count {0};
        std::atomic<ULONGLONG>     g_last_resolve_tick {0};
        std::atomic<std::uint32_t> g_jit_width {0};
        std::atomic<std::uint32_t> g_jit_height {0};
        std::atomic<std::uint32_t> g_jit_seen_resolves {~0U};
        std::atomic<std::uint32_t> g_jit_index {0};
        std::atomic<int>           g_jit_cameras_logged {0};
        std::atomic<int>           g_jit_skipped_logged {0};
        std::uint32_t              g_jit_logged = 0; // under g_mutex

        // Anything larger in P[2][0..1] is a real off-centre projection.
        constexpr float kMaxJitterNdc = 0.01F;

        auto halton(std::uint32_t i, std::uint32_t b) -> float {
            float f = 1.0F;
            float r = 0.0F;
            while (i > 0) {
                f /= static_cast<float>(b);
                r += f * static_cast<float>(i % b);
                i /= b;
            }
            return r;
        }

        auto jitter_wanted() -> bool {
            const auto selection = g_requested.load();
            if (selection.method == Upscaler::off || selection != g_applied.load() ||
                g_failed.load(std::memory_order_relaxed) ||
                !hooks::registry().config<Tag>().jitter.get()) {
                return false;
            }
            // Only while the chosen upscaler is actually resolving.
            return GetTickCount64() - g_last_resolve_tick.load(std::memory_order_relaxed) < 500;
        }

        struct JitterProjection {
            [[maybe_unused]] static constexpr std::string_view name = "DlaaJitter";

            // After `call sub_7FFBFDF128D0`: rax = the 4x4 projection just built
            // (row-major, row-vector), rbx = the camera.
            [[maybe_unused]] static void operator()(mem::Registers &regs) {
                auto *p = reinterpret_cast<float *>(regs.rax); // NOLINT
                if (p == nullptr || !g_building_scene_camera || regs.rbx != g_scene_jitter_camera ||
                    !jitter_wanted()) {
                    return;
                }
                const unsigned w = g_jit_width.load(std::memory_order_relaxed);
                const unsigned h = g_jit_height.load(std::memory_order_relaxed);
                if (w == 0 || h == 0 || p[0] <= 0.0F || p[5] <= 0.0F) { // NOLINT
                    return;
                }
                if (std::abs(p[8]) > kMaxJitterNdc || std::abs(p[9]) > kMaxJitterNdc) { // NOLINT
                    return;
                }
                // Main-view cameras: projection aspect P11 / P00 = width / height.
                const float view_aspect = static_cast<float>(w) / static_cast<float>(h);
                const float proj_aspect = p[5] / p[0]; // NOLINT
                if (std::abs(proj_aspect / view_aspect - 1.0F) > 0.01F) {
                    if (g_jit_skipped_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
                        log::get()->info(
                            "DLAA: not jittering camera 0x{:X} (aspect {:.4f}, view {:.4f})",
                            regs.rbx,
                            proj_aspect,
                            view_aspect);
                    }
                    return;
                }

                // One step per resolved frame, however often cameras update.
                const std::uint32_t resolves = g_resolve_count.load(std::memory_order_relaxed);
                if (g_jit_seen_resolves.exchange(resolves, std::memory_order_relaxed) != resolves) {
                    g_jit_index.fetch_add(1, std::memory_order_relaxed);
                }
                const auto &cfg = hooks::registry().config<Tag>();
                const float factor = sr_factor(g_applied.load());
                const int minimum = factor == 1 ? 1 : static_cast<int>(std::ceil(8 * factor * factor));
                const auto phases =
                    static_cast<std::uint32_t>(std::clamp(cfg.jitter_phases.get(), minimum, 256));
                const std::uint32_t i = (g_jit_index.load(std::memory_order_relaxed) % phases) + 1;
                const float         scale = cfg.jitter_scale.get();
                const float         jx    = (halton(i, 2) - 0.5F) * scale; // pixels, +x right
                const float         jy    = (halton(i, 3) - 0.5F) * scale; // pixels, +y down
                // clip.x += ox * clip.w with clip.w = -z_view, so P[2][0] -= ox.
                p[8] = -(2.0F * jx / static_cast<float>(w));  // NOLINT
                p[9] = -(-2.0F * jy / static_cast<float>(h)); // NOLINT

                if (g_jit_cameras_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
                    log::get()->info("DLAA: jittering camera 0x{:X} (aspect {:.4f})",
                                     regs.rbx,
                                     proj_aspect);
                }
            }
        };

        struct Unjittered {
            std::array<float, 16> m {};
            float                 ox = 0.0F; // NDC offset found in the matrix
            float                 oy = 0.0F;
        };

        auto unjitter(const float *src) -> Unjittered {
            Unjittered u;
            std::memcpy(u.m.data(), src, sizeof(u.m));
            const double r3[3] = {src[12], src[13], src[14]}; // NOLINT
            const double len   = (r3[0] * r3[0]) + (r3[1] * r3[1]) + (r3[2] * r3[2]);
            if (len <= 0.0) {
                return u;
            }
            const auto along = [&](int row) {
                return ((src[(row * 4) + 0] * r3[0]) + (src[(row * 4) + 1] * r3[1]) +
                        (src[(row * 4) + 2] * r3[2])) / // NOLINT
                       len;
            };
            const double ox = along(0);
            const double oy = along(1);
            for (int c = 0; c < 4; ++c) {
                u.m[static_cast<std::size_t>(c)] =
                    static_cast<float>(src[c] - (ox * src[12 + c])); // NOLINT
                u.m[static_cast<std::size_t>(4 + c)] =
                    static_cast<float>(src[4 + c] - (oy * src[12 + c])); // NOLINT
            }
            u.ox = static_cast<float>(ox);
            u.oy = static_cast<float>(oy);
            return u;
        }

        // ---- device-level setup --------------------------------------------

        auto compile(std::string_view entry, ComPtr<ID3D11ComputeShader> &out) -> bool {
            static HMODULE compiler =
                LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (compiler == nullptr) {
                return fail("d3dcompiler_47.dll not found");
            }
            const auto compile_fn =
                reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile"));
            if (compile_fn == nullptr) {
                return fail("D3DCompile not exported");
            }
            ComPtr<ID3DBlob>  code;
            ComPtr<ID3DBlob>  errors;
            const std::string entry_str(entry);
            const HRESULT     hr = compile_fn(kShaderSource.data(),
                                              kShaderSource.size(),
                                              "tonkapatch_dlaa.hlsl",
                                              nullptr,
                                              nullptr,
                                              entry_str.c_str(),
                                              "cs_5_0",
                                              D3DCOMPILE_OPTIMIZATION_LEVEL3,
                                              0,
                                              &code,
                                              &errors);
            if (FAILED(hr)) {
                const std::string_view msg =
                    errors ? std::string_view(static_cast<const char *>(errors->GetBufferPointer()),
                                              errors->GetBufferSize())
                           : std::string_view {};
                return fail(
                    std::format("shader {} failed to compile ({}): {}", entry, hr_str(hr), msg));
            }
            const HRESULT hr2 = g_dev.device->CreateComputeShader(code->GetBufferPointer(),
                                                                  code->GetBufferSize(),
                                                                  nullptr,
                                                                  &out);
            if (FAILED(hr2)) {
                return fail(std::format("CreateComputeShader({}) failed: {}", entry, hr_str(hr2)));
            }
            return true;
        }

        void release_sized() {
#ifdef WD_DXR_LAB
            g_sized.shadows.timing.finish();
#endif
            g_sized = SizedObjects {};
        }

        void release_feature() {
            if (g_feature.handle != nullptr) {
                NVSDK_NGX_D3D11_ReleaseFeature(g_feature.handle);
            }
            g_feature = Feature {};
        }

        auto init_device(ID3D11Device *device) -> bool {
            g_dev.device = device;
            if (!compile("cs_motion", g_dev.cs_motion) || !compile("cs_depth", g_dev.cs_depth) ||
                !compile("cs_depth_ms", g_dev.cs_depth_ms)) {
                return false;
            }
            D3D11_BUFFER_DESC cb {};
            cb.ByteWidth      = sizeof(Constants);
            cb.Usage          = D3D11_USAGE_DYNAMIC;
            cb.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
            cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            const HRESULT hr  = device->CreateBuffer(&cb, nullptr, &g_dev.constants);
            if (FAILED(hr)) {
                return fail(std::format("CreateBuffer failed: {}", hr_str(hr)));
            }
            return true;
        }

        // Device-only setup. No scene camera, render size or depth convention needed.
        auto init_ngx(ID3D11Device *device) -> bool {
            const auto start = GetTickCount64();
            // NGX looks for nvngx_dlss.dll in the game folder and then in the
            // folder this ASI was loaded from, where the release ships it.
            static const std::wstring plugin_dir =
                win32::get_module_path(g_self).parent_path().wstring();
            static const wchar_t *paths[] = {plugin_dir.c_str()};

            NVSDK_NGX_FeatureCommonInfo info {};
            info.PathListInfo.Path   = paths;
            info.PathListInfo.Length = 1;
            // Route NGX messages through our logger without creating NVIDIA log files.
            // Keep the callback set even with logging off: NGX requires a valid
            // callback when DisableOtherLoggingSinks is true or initialization fails.
            const bool logging                   = log::get()->should_log(spdlog::level::critical);
            info.LoggingInfo.LoggingCallback     = &ngx_log;
            info.LoggingInfo.MinimumLoggingLevel = logging ? NVSDK_NGX_LOGGING_LEVEL_ON
                                                           : NVSDK_NGX_LOGGING_LEVEL_OFF;
            info.LoggingInfo.DisableOtherLoggingSinks = true;

            NVSDK_NGX_Result r = NVSDK_NGX_D3D11_Init_with_ProjectID(kNgxProjectId,
                                                                     NVSDK_NGX_ENGINE_TYPE_CUSTOM,
                                                                     "1.0",
                                                                     plugin_dir.c_str(),
                                                                     device,
                                                                     &info);
            if (ngx_failed(r)) {
                return fail(
                    std::format("NGX init failed ({}), needs an NVIDIA RTX GPU and a recent driver",
                                ngx_str(r)));
            }
            g_dev.ngx_init = true;

            r = NVSDK_NGX_D3D11_GetCapabilityParameters(&g_dev.ngx_params);
            if (ngx_failed(r) || g_dev.ngx_params == nullptr) {
                return fail(std::format("NGX GetCapabilityParameters failed ({})", ngx_str(r)));
            }

            int available    = 0;
            int needs_driver = 0;
            int init_result  = 0;
            NVSDK_NGX_Parameter_GetI(g_dev.ngx_params,
                                     NVSDK_NGX_Parameter_SuperSampling_Available,
                                     &available);
            NVSDK_NGX_Parameter_GetI(g_dev.ngx_params,
                                     NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver,
                                     &needs_driver);
            NVSDK_NGX_Parameter_GetI(g_dev.ngx_params,
                                     NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult,
                                     &init_result);
            if (needs_driver != 0) {
                return fail("DLSS needs a newer NVIDIA driver");
            }
            if (available == 0) {
                return fail(std::format(
                    "DLSS is not available (init result {}), is nvngx_dlss.dll next to the ASI?",
                    ngx_str(static_cast<NVSDK_NGX_Result>(init_result))));
            }
            g_dev.ngx_available = true;
            log::get()->info("DLAA: NGX ready, DLSS available ({} ms)", GetTickCount64() - start);
            return true;
        }

        // ---- size-dependent resources --------------------------------------

        auto make_tex(UINT w, UINT h, DXGI_FORMAT fmt, UINT bind, ComPtr<ID3D11Texture2D> &tex)
            -> HRESULT {
            D3D11_TEXTURE2D_DESC d {};
            d.Width            = w;
            d.Height           = h;
            d.MipLevels        = 1;
            d.ArraySize        = 1;
            d.Format           = fmt;
            d.SampleDesc.Count = 1;
            d.Usage            = D3D11_USAGE_DEFAULT;
            d.BindFlags        = bind;
            return g_dev.device->CreateTexture2D(&d, nullptr, &tex);
        }

        auto ensure_sized(
            UINT w, UINT h, UINT tw, UINT th, DXGI_FORMAT color_fmt, DXGI_FORMAT out_fmt) -> bool {
            const bool upscale = tw != w;
            if (upscale)
                color_fmt = out_fmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
            if (g_sized.depth && g_sized.width == w && g_sized.height == h &&
                g_sized.target_w == tw && g_sized.target_h == th &&
                g_sized.color_format == color_fmt && g_sized.out_format == out_fmt) {
                return true;
            }
            release_sized();
            release_feature();
            g_have_last = false;

            auto          *dev = g_dev.device.Get();
            constexpr UINT srv = D3D11_BIND_SHADER_RESOURCE;
            constexpr UINT uav = D3D11_BIND_UNORDERED_ACCESS;
            HRESULT hr = S_OK;
            if (color_fmt != DXGI_FORMAT_UNKNOWN)
                hr = make_tex(w, h, color_fmt, upscale ? srv | uav : srv, g_sized.color);
            if (SUCCEEDED(hr) && upscale) {
                hr = dev->CreateUnorderedAccessView(g_sized.color.Get(),
                                                    nullptr,
                                                    &g_sized.color_uav);
            }
            if (SUCCEEDED(hr)) {
                hr = make_tex(w, h, DXGI_FORMAT_R16G16_FLOAT, srv | uav, g_sized.mv);
            }
            if (SUCCEEDED(hr)) {
                hr = dev->CreateUnorderedAccessView(g_sized.mv.Get(), nullptr, &g_sized.mv_uav);
            }
            if (SUCCEEDED(hr) && out_fmt != DXGI_FORMAT_UNKNOWN) {
                hr = make_tex(tw, th, out_fmt, srv | uav, g_sized.out);
            }
            if (SUCCEEDED(hr) && upscale) {
                hr = dev->CreateShaderResourceView(g_sized.out.Get(), nullptr, &g_sized.out_srv);
            }
            if (SUCCEEDED(hr) && upscale) {
                ComPtr<ID3D11Texture2D> composite;
                hr = make_tex(tw,
                              th,
                              DXGI_FORMAT_R8G8B8A8_TYPELESS,
                              srv | uav | D3D11_BIND_RENDER_TARGET,
                              composite);
                D3D11_RENDER_TARGET_VIEW_DESC rt {};
                rt.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                rt.Format        = DXGI_FORMAT_R8G8B8A8_UNORM;
                if (SUCCEEDED(hr))
                    hr = dev->CreateRenderTargetView(composite.Get(), &rt, &g_sized.hud_target);
                rt.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                if (SUCCEEDED(hr))
                    hr = dev->CreateRenderTargetView(composite.Get(), &rt, &g_sized.hud_srgb);
                D3D11_UNORDERED_ACCESS_VIEW_DESC write {};
                write.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
                write.Format        = DXGI_FORMAT_R8G8B8A8_UNORM;
                if (SUCCEEDED(hr))
                    hr = dev->CreateUnorderedAccessView(composite.Get(),
                                                        &write,
                                                        &g_sized.composite_uav);
                D3D11_SHADER_RESOURCE_VIEW_DESC read {};
                read.ViewDimension       = D3D11_SRV_DIMENSION_TEXTURE2D;
                read.Texture2D.MipLevels = 1;
                read.Format              = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                if (SUCCEEDED(hr))
                    hr = dev->CreateShaderResourceView(composite.Get(),
                                                       &read,
                                                       &g_sized.composite_srv);
            }
            if (SUCCEEDED(hr) && upscale) {
                ComPtr<ID3D11Texture2D> depth;
                hr =
                    make_tex(tw, th, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_BIND_DEPTH_STENCIL, depth);
                if (SUCCEEDED(hr))
                    hr = dev->CreateDepthStencilView(depth.Get(), nullptr, &g_sized.hud_depth);
            }
            if (SUCCEEDED(hr)) {
                hr = make_tex(w, h, DXGI_FORMAT_R32_FLOAT, srv | uav, g_sized.depth);
            }
            if (SUCCEEDED(hr)) {
                hr =
                    dev->CreateShaderResourceView(g_sized.depth.Get(), nullptr, &g_sized.depth_srv);
            }
            if (SUCCEEDED(hr)) {
                hr = dev->CreateUnorderedAccessView(g_sized.depth.Get(),
                                                    nullptr,
                                                    &g_sized.depth_uav);
            }
            if (FAILED(hr)) {
                release_sized();
                return fail(std::format("creating {}x{} textures failed: {}", w, h, hr_str(hr)));
            }
            g_sized.width        = w;
            g_sized.height       = h;
            g_sized.target_w     = tw;
            g_sized.target_h     = th;
            g_sized.color_format = color_fmt;
            g_sized.out_format   = out_fmt;
            log::get()->info(
                "DLAA: textures created for {}x{} (colour format {}, output format {})",
                w,
                h,
                static_cast<int>(color_fmt),
                static_cast<int>(out_fmt));
            return true;
        }

        auto ensure_feature(ID3D11DeviceContext *ctx, int preset, bool depth_inverted) -> bool {
            if (!g_dev.ngx_available)
                return fail("DLSS is unavailable on this device");
            if (g_feature.handle != nullptr && g_feature.preset == preset &&
                g_feature.depth_inverted == depth_inverted) {
                return true;
            }
            release_feature();
            g_have_last = false;

            NVSDK_NGX_Parameter_SetUI(g_dev.ngx_params,
                                      g_mode.hint,
                                      static_cast<unsigned int>(preset));

            NVSDK_NGX_DLSS_Create_Params cp {};
            cp.Feature.InWidth            = g_sized.width;
            cp.Feature.InHeight           = g_sized.height;
            cp.Feature.InTargetWidth      = g_sized.target_w;
            cp.Feature.InTargetHeight     = g_sized.target_h;
            cp.Feature.InPerfQualityValue = g_mode.quality;
            cp.InFeatureCreateFlags       = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                                            NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
            if (!g_sized.out_srv)
                cp.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
            if (depth_inverted) {
                cp.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
            }

            NVSDK_NGX_Handle      *handle = nullptr;
            const NVSDK_NGX_Result r =
                NGX_D3D11_CREATE_DLSS_EXT(ctx, &handle, g_dev.ngx_params, &cp);
            if (ngx_failed(r) || handle == nullptr) {
                return fail(std::format("creating the DLSS feature failed ({})", ngx_str(r)));
            }
            g_feature.handle         = handle;
            g_feature.preset         = preset;
            g_feature.depth_inverted = depth_inverted;
            log::get()->info("DLAA: DLSS feature created, {}x{}, preset {}, depth {}",
                             g_sized.width,
                             g_sized.height,
                             preset > 0 ? std::string(1, static_cast<char>('A' + preset - 1))
                                        : "default",
                             depth_inverted ? "inverted" : "normal");
            return true;
        }

        // Preserve compute state around DLAA.
        class StateScope {
          public:
            explicit StateScope(ID3D11DeviceContext *ctx) : ctx_(ctx) {
                ctx_->CSGetShader(&cs_, nullptr, nullptr);
                ctx_->CSGetConstantBuffers(0, kCb, cbs_.data());
                ctx_->CSGetSamplers(0, kSamp, samps_.data());
                ctx_->CSGetShaderResources(0, kSrv, srvs_.data());
                ctx_->CSGetUnorderedAccessViews(0, kUav, uavs_.data());
            }
            ~StateScope() {
                ctx_->CSSetShader(cs_, nullptr, 0);
                ctx_->CSSetConstantBuffers(0, kCb, cbs_.data());
                ctx_->CSSetSamplers(0, kSamp, samps_.data());
                ctx_->CSSetShaderResources(0, kSrv, srvs_.data());
                ctx_->CSSetUnorderedAccessViews(0, kUav, uavs_.data(), nullptr);
                release(cs_);
                for (auto *p : cbs_)
                    release(p);
                for (auto *p : samps_)
                    release(p);
                for (auto *p : srvs_)
                    release(p);
                for (auto *p : uavs_)
                    release(p);
            }
            StateScope(const StateScope &)            = delete;
            StateScope &operator=(const StateScope &) = delete;

          private:
            template<class T>
            static void release(T *p) {
                if (p != nullptr) {
                    p->Release();
                }
            }
            static constexpr UINT kCb   = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
            static constexpr UINT kSamp = D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT;
            static constexpr UINT kSrv  = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
            static constexpr UINT kUav  = D3D11_PS_CS_UAV_REGISTER_COUNT;

            ID3D11DeviceContext                          *ctx_;
            ID3D11ComputeShader                          *cs_ = nullptr;
            std::array<ID3D11Buffer *, kCb>               cbs_ {};
            std::array<ID3D11SamplerState *, kSamp>       samps_ {};
            std::array<ID3D11ShaderResourceView *, kSrv>  srvs_ {};
            std::array<ID3D11UnorderedAccessView *, kUav> uavs_ {};
        };

        void clear_cs(ID3D11DeviceContext *ctx) {
            std::array<ID3D11ShaderResourceView *, 4>  no_srv {};
            std::array<ID3D11UnorderedAccessView *, 2> no_uav {};
            ctx->CSSetShaderResources(0, static_cast<UINT>(no_srv.size()), no_srv.data());
            ctx->CSSetUnorderedAccessViews(0,
                                           static_cast<UINT>(no_uav.size()),
                                           no_uav.data(),
                                           nullptr);
        }

        void log_matrix(std::string_view name, const float *m) {
            log::get()->info(
                "DLAA: {} [{:.5g} {:.5g} {:.5g} {:.5g} | {:.5g} {:.5g} {:.5g} {:.5g} | {:.5g} {:.5g} "
                "{:.5g} {:.5g} | {:.5g} {:.5g} {:.5g} {:.5g}]",
                name,
                m[0],
                m[1],
                m[2],
                m[3],
                m[4],
                m[5],
                m[6],
                m[7],
                m[8],
                m[9],
                m[10],
                m[11],
                m[12],
                m[13],
                m[14],
                m[15]); // NOLINT
        }

        // Copies subresource 0 of a single-sample texture to the CPU and writes
        // it as tightly packed rows. Returns the texture description.
        auto dump_texture(ID3D11DeviceContext         *ctx,
                          ID3D11Texture2D             *tex,
                          const std::filesystem::path &path,
                          D3D11_TEXTURE2D_DESC        &desc) -> bool {
            tex->GetDesc(&desc);
            if (desc.SampleDesc.Count != 1) {
                return false;
            }
            D3D11_TEXTURE2D_DESC sd = desc;
            sd.MipLevels            = 1;
            sd.ArraySize            = 1;
            sd.Usage                = D3D11_USAGE_STAGING;
            sd.BindFlags            = 0;
            sd.CPUAccessFlags       = D3D11_CPU_ACCESS_READ;
            sd.MiscFlags            = 0;
            ComPtr<ID3D11Texture2D> staging;
            if (FAILED(g_dev.device->CreateTexture2D(&sd, nullptr, &staging))) {
                return false;
            }
            ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, tex, 0, nullptr);
            D3D11_MAPPED_SUBRESOURCE m {};
            if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                return false;
            }
            const UINT row = m.RowPitch;
            FILE      *f   = nullptr;
            bool       ok  = _wfopen_s(&f, path.c_str(), L"wb") == 0 && f != nullptr;
            if (ok) {
                // Bytes per row from the pitch is safe for the formats we dump
                // (no padding beyond the row for 2560-wide 4/8-byte texels).
                std::fwrite(&row, sizeof(row), 1, f);
                for (UINT y = 0; y < desc.Height; ++y) {
                    std::fwrite(static_cast<const std::byte *>(m.pData) +
                                    static_cast<std::size_t>(y) * row,
                                1,
                                row,
                                f);
                }
                std::fclose(f);
            }
            ctx->Unmap(staging.Get(), 0);
            return ok;
        }

        // Logs the velocity target once, and on F9 dumps it with our camera
        // vectors, depth and colour for offline comparison.
        struct VelocityInput {
            ID3D11ShaderResourceView *srv  = nullptr; // engine-owned, valid for this resolve
            std::uint32_t             mode = 0;       // shader g_vel_mode
        };

        // The game's velocity target for this frame, if it matches the resolve.
        auto velocity_input(UINT                             w,
                            UINT                             h,
                            ComPtr<ID3D11Texture2D>         &tex,
                            D3D11_SHADER_RESOURCE_VIEW_DESC &vd,
                            D3D11_TEXTURE2D_DESC            &desc) -> VelocityInput {
            void                     *vh  = g_velocity_handle.load(std::memory_order_relaxed);
            ID3D11ShaderResourceView *vel = vh != nullptr ? read_engine_srv(vh) : nullptr;
            if (vel == nullptr || !probe_srv(vel, &vd)) {
                return {};
            }
            ComPtr<ID3D11Resource> r;
            vel->GetResource(&r);
            if (FAILED(r.As(&tex))) {
                return {};
            }
            tex->GetDesc(&desc);
            if (desc.Width != w || desc.Height != h || vd.Format != DXGI_FORMAT_R16G16_FLOAT) {
                return {};
            }
            if (vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
                return {vel, 1};
            }
            if (vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS) {
                return {vel, 2};
            }
            return {};
        }

        void velocity_probe(ID3D11DeviceContext      *ctx,
                            ID3D11ShaderResourceView *txaa_depth,
                            UINT                      w,
                            UINT                      h,
                            const float              *cur,
                            const float              *prior,
                            float                     jx,
                            float                     jy,
                            bool                      dump_enabled) {
            void                           *vh  = g_velocity_handle.load(std::memory_order_relaxed);
            void                           *dh  = g_depth_handle.load(std::memory_order_relaxed);
            ID3D11ShaderResourceView       *vel = vh != nullptr ? read_engine_srv(vh) : nullptr;
            D3D11_SHADER_RESOURCE_VIEW_DESC vd {};
            const bool                      vel_ok = vel != nullptr && probe_srv(vel, &vd);
            ComPtr<ID3D11Texture2D>         vtex;
            D3D11_TEXTURE2D_DESC            vdesc {};
            if (vel_ok) {
                ComPtr<ID3D11Resource> r;
                vel->GetResource(&r);
                if (SUCCEEDED(r.As(&vtex))) {
                    vtex->GetDesc(&vdesc);
                }
            }
            if (!g_velocity_logged) {
                g_velocity_logged              = true;
                ID3D11ShaderResourceView *dsrv = dh != nullptr ? read_engine_srv(dh) : nullptr;
                log::get()->info("DLAA: velocity probe: frame+40 SRV {} TXAA depth SRV {} ({})",
                                 static_cast<void *>(dsrv),
                                 static_cast<void *>(txaa_depth),
                                 dsrv == txaa_depth ? "match, handle layout confirmed"
                                                    : "MISMATCH");
                if (vtex) {
                    log::get()->info(
                        "DLAA: velocity target {}x{} x{} format {} (view format {}, dimension {}), "
                        "bind 0x{:X}",
                        vdesc.Width,
                        vdesc.Height,
                        vdesc.SampleDesc.Count,
                        static_cast<int>(vdesc.Format),
                        static_cast<int>(vd.Format),
                        static_cast<int>(vd.ViewDimension),
                        vdesc.BindFlags);
                } else {
                    log::get()->info("DLAA: velocity target not readable (handle {}, srv {})",
                                     vh,
                                     static_cast<void *>(vel));
                }
            }

            if (!dump_enabled) {
                return;
            }
            const bool down  = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
            const bool press = down && !g_dump_key_down;
            g_dump_key_down  = down;
            if (!press) {
                return;
            }
            wchar_t self[MAX_PATH] {};
            GetModuleFileNameW(g_self, self, MAX_PATH);
            const std::filesystem::path dir =
                std::filesystem::path(self).parent_path() / L"WD_TonkaPatch_velocity";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            const int  n    = g_dump_index++;
            const auto name = [&](const char *what) {
                return dir / std::format(L"{:02}_{}.bin",
                                         n,
                                         std::wstring(what, what + std::strlen(what)));
            };
            D3D11_TEXTURE2D_DESC d_vel {}, d_mv {}, d_depth {}, d_col {};
            const bool           a = vtex && dump_texture(ctx, vtex.Get(), name("velocity"), d_vel);
            const bool           b = dump_texture(ctx, g_sized.mv.Get(), name("camera_mv"), d_mv);
            const bool           c = dump_texture(ctx, g_sized.depth.Get(), name("depth"), d_depth);
            const bool           e = dump_texture(ctx, g_sized.color.Get(), name("colour"), d_col);
            FILE                *f = nullptr;
            if (_wfopen_s(&f, name("meta").replace_extension(L".txt").c_str(), L"w") == 0 &&
                f != nullptr) {
                std::fprintf(f, "size %u %u\njitter_px %.6f %.6f\n", w, h, jx, jy);
                std::fprintf(
                    f,
                    "velocity %d format %d\ncamera_mv %d format %d\ndepth %d format %d\ncolour %d format %d\n",
                    a,
                    static_cast<int>(d_vel.Format),
                    b,
                    static_cast<int>(d_mv.Format),
                    c,
                    static_cast<int>(d_depth.Format),
                    e,
                    static_cast<int>(d_col.Format));
                std::fprintf(f, "mvp_current");
                for (int i = 0; i < 16; ++i) {
                    std::fprintf(f, " %.9g", cur[i]);
                }
                std::fprintf(f, "\nmvp_prior");
                for (int i = 0; i < 16; ++i) {
                    std::fprintf(f, " %.9g", prior[i]);
                }
                std::fprintf(f, "\n");
                std::fclose(f);
            }
            log::get()->info(
                "DLAA: velocity dump {} written (velocity {}, camera {}, depth {}, colour {})",
                n,
                a,
                b,
                c,
                e);
        }

        auto evaluate_dlss(ID3D11DeviceContext *ctx, float x, float y, bool reset) -> bool {
            NVSDK_NGX_D3D11_DLSS_Eval_Params ep {};
            ep.Feature.pInColor                 = g_sized.color.Get();
            ep.Feature.pInOutput                = g_sized.out.Get();
            ep.pInDepth                         = g_sized.depth.Get();
            ep.pInMotionVectors                 = g_sized.mv.Get();
            ep.InJitterOffsetX                  = x;
            ep.InJitterOffsetY                  = y;
            ep.InRenderSubrectDimensions.Width  = g_sized.width;
            ep.InRenderSubrectDimensions.Height = g_sized.height;
            ep.InReset                          = reset ? 1 : 0;
            ep.InMVScaleX = ep.InMVScaleY = 1.0F;
            const auto result =
                NGX_D3D11_EVALUATE_DLSS_EXT(ctx, g_feature.handle, g_dev.ngx_params, &ep);
            if (ngx_failed(result)) {
                fail(std::format("DLSS evaluate failed ({})", ngx_str(result)));
                g_ngx_failed.store(true);
                return false;
            }
            return true;
        }

        auto evaluate(ID3D11DeviceContext *ctx, float x, float y, bool reset) -> bool {
            if (d3d12_sr()) {
                const fsr_sr::Inputs inputs {g_sized.color.Get(),
                                             g_sized.depth.Get(),
                                             g_sized.mv.Get(),
                                             g_sized.out.Get(),
                                             x,
                                             y,
                                             reset,
                                             g_sr_inverted,
                                             !g_sized.out_srv,
                                             g_sr_camera.data()};
                const auto record = g_method == Upscaler::xess ? xess_sr::record : nullptr;
                if (!fsr_sr::evaluate(ctx, inputs, record)) {
                    xess_sr::shutdown();
                    fail("D3D12 super resolution dispatch failed");
                    g_ngx_failed.store(true);
                    return false;
                }
            } else if (!evaluate_dlss(ctx, x, y, reset)) {
                return false;
            }
            const auto frames = g_resolve_count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (g_sized.out_srv && (frames == 300 || frames == 1200)) {
                log::get()->info("Upscaling: {} frames submitted, jitter ({:.4f}, {:.4f})",
                                 frames,
                                 x,
                                 y);
            }
            g_last_resolve_tick.store(GetTickCount64(), std::memory_order_relaxed);
            return true;
        }

        // FireUi binds the post-effect colour with a depth/stencil surface,
        // then the output quad applies the game's display transform. Resolve
        // before the first UI draw, not after it, and keep that transform last.
        struct Pending {
            float x, y;
            bool  reset;
            bool  resolved = false;
            bool  native_capture = false;
        };
        Pending                               g_pending {};
        std::atomic<ID3D11DeviceContext *>    g_waiting {};
        std::array<safetyhook::InlineHook, 4> g_draws;

        auto dimensions(ID3D11View *view, UINT w, UINT h) -> bool {
            if (!view)
                return false;
            ComPtr<ID3D11Resource>  resource;
            ComPtr<ID3D11Texture2D> tex;
            view->GetResource(&resource);
            if (FAILED(resource.As(&tex)))
                return false;
            D3D11_TEXTURE2D_DESC desc {};
            tex->GetDesc(&desc);
            return desc.Width == w && desc.Height == h && desc.SampleDesc.Count == 1;
        }

        auto upscale_scene(ID3D11DeviceContext *ctx, const ComPtr<ID3D11ShaderResourceView> &source)
            -> bool {
            g_waiting.store(nullptr);
            // Use the same compute scope as DLAA. The sRGB view supplies linear colour.
            StateScope scope(ctx);
            ctx->CSSetShader(g_dev.cs_color.Get(), nullptr, 0);
            ctx->CSSetShaderResources(4, 1, source.GetAddressOf());
            ctx->CSSetUnorderedAccessViews(2, 1, g_sized.color_uav.GetAddressOf(), nullptr);
            ctx->Dispatch((g_sized.width + 7) / 8, (g_sized.height + 7) / 8, 1);
            ID3D11ShaderResourceView  *no_source = nullptr;
            ID3D11UnorderedAccessView *no_output = nullptr;
            ctx->CSSetShaderResources(4, 1, &no_source);
            ctx->CSSetUnorderedAccessViews(2, 1, &no_output, nullptr);
            if (!evaluate(ctx, g_pending.x, g_pending.y, g_pending.reset))
                return false;
            g_pending.resolved = true;
            return true;
        }

        // Masked FireUi shaders discard pixels using t1.a at
        // (SV_Position.xy - (cb0[35].xy - cb1[3].xy) / 2) * cb1[3].zw.
        // Both sizes must follow the native viewport. Patch GPU copies only;
        // the engine reuses the original constants for other passes.
        template<class Draw>
        void draw_masked_ui(ID3D11DeviceContext *ctx, Draw original) {
            ComPtr<ID3D11ShaderResourceView> mask;
            ctx->PSGetShaderResources(1, 1, &mask);
            if (!dimensions(mask.Get(), g_sized.width, g_sized.height))
                return original();
            D3D11_SHADER_RESOURCE_VIEW_DESC view {};
            mask->GetDesc(&view);
            if (view.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
                view.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
                return original();

            ComPtr<ID3D11Buffer> saved[2];
            ctx->PSGetConstantBuffers(0, 1, &saved[0]);
            ctx->PSGetConstantBuffers(1, 1, &saved[1]);
            if (!saved[0] || !saved[1])
                return original();
            const float    w = float(g_sized.target_w), h = float(g_sized.target_h);
            const float    screen[]  = {w, h, 1.0F / w, 1.0F / h};
            constexpr UINT offsets[] = {35 * 16, 3 * 16};
            auto          &buffers   = g_sized.mask_buffers;
            auto          &scratch   = g_sized.mask_scratch;
            for (UINT i = 0; i < 2; ++i) {
                D3D11_BUFFER_DESC source {}, desc {};
                saved[i]->GetDesc(&source);
                if (source.ByteWidth < (i == 0 ? 39U : 21U) * 16)
                    return original();
                if (buffers[i])
                    buffers[i]->GetDesc(&desc);
                if (!scratch[i] || desc.ByteWidth != source.ByteWidth) {
                    desc.ByteWidth = source.ByteWidth;
                    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                    if (FAILED(g_dev.device->CreateBuffer(&desc, nullptr, &buffers[i])))
                        return original();
                    desc.BindFlags = 0;
                    if (FAILED(g_dev.device->CreateBuffer(&desc, nullptr, &scratch[i])))
                        return original();
                }
                // D3D11 can silently drop partial updates to constant buffers.
                // Edit an ordinary buffer and copy the whole result back.
                ctx->CopyResource(scratch[i].Get(), saved[i].Get());
                const D3D11_BOX box {offsets[i], 0, 0, offsets[i] + 16, 1, 1};
                ctx->UpdateSubresource(scratch[i].Get(), 0, &box, screen, 0, 0);
                ctx->CopyResource(buffers[i].Get(), scratch[i].Get());
            }
            static bool logged = false;
            if (!logged) {
                log::get()->info("Upscaling: native FireUi occlusion mask {}x{}", w, h);
                logged = true;
            }
            ID3D11Buffer *native[]  = {buffers[0].Get(), buffers[1].Get()};
            ID3D11Buffer *restore[] = {saved[0].Get(), saved[1].Get()};
            ctx->PSSetConstantBuffers(0, 2, native);
            original();
            ctx->PSSetConstantBuffers(0, 2, restore);
        }

        // Only the scene-sized sRGB colour + depth combination is the FireUi
        // pass. Earlier fullscreen post effects have no depth attached.
        template<class Draw>
        auto draw_ui(ID3D11DeviceContext    *ctx,
                     ID3D11RenderTargetView *target,
                     ID3D11DepthStencilView *depth,
                     D3D11_VIEWPORT          vp,
                     Draw                    original) -> bool {
            D3D11_RENDER_TARGET_VIEW_DESC view {};
            target->GetDesc(&view);
            const bool srgb = view.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                              view.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            if (!srgb && view.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
                view.Format != DXGI_FORMAT_R8G8B8A8_UNORM)
                return false;
            ComPtr<ID3D11Resource> scene;
            target->GetResource(&scene);
            if (!g_pending.resolved) {
                if (!dimensions(target, g_sized.width, g_sized.height))
                    return false;
                if (scene.Get() != g_sized.scene.Get()) {
                    D3D11_SHADER_RESOURCE_VIEW_DESC srv {};
                    srv.Format              = view.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                                      view.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
                                                  ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
                                                  : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                    srv.ViewDimension       = D3D11_SRV_DIMENSION_TEXTURE2D;
                    srv.Texture2D.MipLevels = 1;
                    ComPtr<ID3D11ShaderResourceView> source;
                    if (FAILED(g_dev.device->CreateShaderResourceView(scene.Get(), &srv, &source)))
                        return false;
                    g_sized.scene_srv = std::move(source);
                    g_sized.scene     = scene;
                }
                ctx->OMSetRenderTargets(0, nullptr, nullptr);
                if (!upscale_scene(ctx, g_sized.scene_srv)) {
                    ctx->OMSetRenderTargets(1, &target, depth);
                    return false;
                }
                {
                    StateScope scope(ctx);
                    ctx->CSSetShader(g_dev.cs_composite.Get(), nullptr, 0);
                    ctx->CSSetShaderResources(4, 1, g_sized.out_srv.GetAddressOf());
                    ctx->CSSetUnorderedAccessViews(2,
                                                   1,
                                                   g_sized.composite_uav.GetAddressOf(),
                                                   nullptr);
                    ctx->Dispatch((g_sized.target_w + 7) / 8, (g_sized.target_h + 7) / 8, 1);
                }
                g_waiting.store(ctx);
                ctx->ClearDepthStencilView(g_sized.hud_depth.Get(),
                                           D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL,
                                           1,
                                           0);
                static bool logged = false;
                if (!logged) {
                    log::get()->info("Upscaling: native FireUi before display transform, {}x{}, RTV {}",
                                     g_sized.target_w,
                                     g_sized.target_h,
                                     int(view.Format));
                    logged = true;
                }
            } else if (scene.Get() != g_sized.scene.Get())
                return false;

            const float          sx = float(g_sized.target_w) / float(g_sized.width);
            const float          sy = float(g_sized.target_h) / float(g_sized.height);
            const D3D11_VIEWPORT native {vp.TopLeftX * sx,
                                         vp.TopLeftY * sy,
                                         vp.Width * sx,
                                         vp.Height * sy,
                                         vp.MinDepth,
                                         vp.MaxDepth};
            UINT                 count = 1;
            D3D11_RECT           clip {};
            ctx->RSGetScissorRects(&count, &clip);
            if (count == 1) {
                const D3D11_RECT scaled {std::lround(clip.left * sx),
                                         std::lround(clip.top * sy),
                                         std::lround(clip.right * sx),
                                         std::lround(clip.bottom * sy)};
                ctx->RSSetScissorRects(1, &scaled);
            }
            auto &hud = srgb ? g_sized.hud_srgb : g_sized.hud_target;
            ctx->OMSetRenderTargets(1, hud.GetAddressOf(), g_sized.hud_depth.Get());
            ctx->RSSetViewports(1, &native);
            draw_masked_ui(ctx, original);
            ctx->RSSetViewports(1, &vp);
            if (count == 1)
                ctx->RSSetScissorRects(1, &clip);
            ctx->OMSetRenderTargets(1, &target, depth);
            return true;
        }

        // At native resolution FireUi can draw straight to the back buffer.
        // Otherwise keep the unblended scene until the output shader is bound.
        void before_native_ui(ID3D11DeviceContext *ctx, ID3D11RenderTargetView *target) {
            if (g_pending.resolved || !dimensions(target, g_sized.width, g_sized.height))
                return;
            D3D11_RENDER_TARGET_VIEW_DESC view {};
            target->GetDesc(&view);
            const bool bgra = view.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                              view.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
            if (!bgra && view.Format != DXGI_FORMAT_R8G8B8A8_UNORM &&
                view.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
                return;
            ComPtr<ID3D11Resource> scene;
            target->GetResource(&scene);
            if (proxy_present::capture_hudless(ctx, scene.Get())) {
                g_waiting.store(nullptr);
                return;
            }
            if (scene.Get() != g_sized.scene.Get()) {
                const auto                      fmt = bgra ? DXGI_FORMAT_B8G8R8A8_TYPELESS
                                                           : DXGI_FORMAT_R8G8B8A8_TYPELESS;
                D3D11_SHADER_RESOURCE_VIEW_DESC read {};
                read.Format              = bgra ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
                                                : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                read.ViewDimension       = D3D11_SRV_DIMENSION_TEXTURE2D;
                read.Texture2D.MipLevels = 1;
                if (FAILED(make_tex(g_sized.width,
                                    g_sized.height,
                                    fmt,
                                    D3D11_BIND_SHADER_RESOURCE,
                                    g_sized.before_ui)) ||
                    FAILED(g_dev.device->CreateShaderResourceView(g_sized.before_ui.Get(),
                                                                  &read,
                                                                  &g_sized.before_ui_srv))) {
                    g_waiting.store(nullptr);
                    return;
                }
                g_sized.scene = scene;
            }
            ctx->CopyResource(g_sized.before_ui.Get(), scene.Get());
            g_pending.resolved = true;
        }

        template<class Draw>
        void capture_output(ID3D11DeviceContext      *ctx,
                            ID3D11RenderTargetView   *target,
                            ID3D11ShaderResourceView *image,
                            Draw                      original) {
            ComPtr<ID3D11Resource> output;
            target->GetResource(&output);
            if (!proxy_present::is_backbuffer(output.Get()))
                return;
            // Use the game's own display transform so the two images differ only by UI.
            ctx->PSSetShaderResources(0, 1, &image);
            original();
            proxy_present::capture_hudless(ctx, output.Get());
        }

        template<class Draw>
        auto output_draw(ID3D11DeviceContext *ctx, Draw original) -> bool {
            UINT           n = 1;
            D3D11_VIEWPORT vp {};
            ctx->RSGetViewports(&n, &vp);
            if (n != 1)
                return false;
            ComPtr<ID3D11RenderTargetView> target;
            ComPtr<ID3D11DepthStencilView> depth;
            ctx->OMGetRenderTargets(1, &target, &depth);
            if (g_pending.native_capture && depth) {
                if (frame_generation::in_hud_pass())
                    before_native_ui(ctx, target.Get());
                return false;
            }
            if (target && depth)
                return draw_ui(ctx, target.Get(), depth.Get(), vp, original);
            if (vp.Width != float(g_sized.target_w) || vp.Height != float(g_sized.target_h) ||
                !dimensions(target.Get(), g_sized.target_w, g_sized.target_h))
                return false;
            ComPtr<ID3D11ShaderResourceView> source;
            ctx->PSGetShaderResources(0, 1, &source);
            if (!dimensions(source.Get(), g_sized.width, g_sized.height))
                return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC view {};
            source->GetDesc(&view);
            if ((view.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB &&
                 view.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) ||
                view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
                view.Texture2D.MostDetailedMip != 0)
                return false;

            if (g_pending.native_capture) {
                ComPtr<ID3D11Resource> scene;
                source->GetResource(&scene);
                if (g_pending.resolved && scene.Get() == g_sized.scene.Get()) {
                    g_waiting.store(nullptr);
                    capture_output(ctx, target.Get(), g_sized.before_ui_srv.Get(), original);
                    ctx->PSSetShaderResources(0, 1, source.GetAddressOf());
                }
                return false;
            }
            g_waiting.store(nullptr);
            const bool has_ui = g_pending.resolved;
            if (has_ui) {
                ComPtr<ID3D11Resource> resource;
                source->GetResource(&resource);
                if (resource.Get() != g_sized.scene.Get())
                    return fail("FireUi target changed before output");
            } else if (!upscale_scene(ctx, source))
                return false; // HUD hidden
            auto &image = has_ui ? g_sized.composite_srv : g_sized.out_srv;
            if (has_ui && standalone_fg())
                capture_output(ctx, target.Get(), g_sized.out_srv.Get(), original);
            ctx->PSSetShaderResources(0, 1, image.GetAddressOf());
            original();
            ctx->PSSetShaderResources(0, 1, source.GetAddressOf());
            if (!g_announced) {
                log::get()->info("Upscaling: active, {}x{} -> {}x{}, input format {}",
                                 g_sized.width,
                                 g_sized.height,
                                 g_sized.target_w,
                                 g_sized.target_h,
                                 static_cast<int>(view.Format));
                g_announced = true;
            }
            return true;
        }

#ifdef WD_DXR_LAB
        std::atomic<ID3D11DeviceContext *> g_sun_context {};
        std::atomic<bool> g_trace_mask {};
        unsigned                           g_sun_misses = 0;
        bool                               g_sun_tagged = false;
        std::atomic<unsigned>              g_sun_draws {};
        std::atomic<unsigned>              g_sun_other {};
        std::atomic<bool>                  g_filter_depth {};
        std::atomic<bool>                  g_probe_geometry {};
        std::atomic<bool>                  g_capture_vehicles {};

        template<class Action>
        void probe_geometry(Action action) {
            auto &geometry = g_sized.geometry;
            try {
                action(geometry);
            } catch (...) {
                geometry.disabled = true;
                geometry.recording = false;
                log::get()->warn("DXR lab: geometry sampling disabled; keeping native dynamic shadows");
            }
            g_probe_geometry.store(geometry.recording, std::memory_order_relaxed);
        }

        void log_sun_frame_time() {
            static ULONGLONG start = 0, last = 0;
            static int       mode   = -1;
            static UINT      frames = 0;
            const auto       now    = GetTickCount64();
            if (mode != dxr_lab::mode || now - last > 500) {
                mode   = dxr_lab::mode;
                start  = now;
                frames = 0;
            } else if (now - start >= 2000) {
                ++frames;
                const double ms = double(now - start) / frames;
                log::get()->info("DXR lab: {} base frames {:.2f} ms ({:.1f} fps)",
                                 dxr_lab::mode_name(mode),
                                 ms,
                                 1000 / ms);
                start  = now;
                frames = 0;
            } else {
                ++frames;
            }
            last=now;
        }

        template<class Draw>
        bool sunlight(ID3D11DeviceContext *ctx,
                      std::size_t          index,
                      UINT                 count,
                      dxr_lab::Batch       batch,
                      UINT                 instances,
                      Draw                 original) {
            auto *expected = g_sun_context.load(std::memory_order_relaxed);
            if (!expected)
                return false;
            // Deferred contexts do not support state getters. Never dispatch
            // immediate work against a command list still being recorded.
            if (ctx != expected && ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED) {
                if (!g_sun_other.fetch_or(1))
                    log::get()->info("DXR lab: observed deferred-context draws");
                return false;
            }
            if (ctx == expected)
                ++g_sun_draws;
            if (ctx == expected && batch.instances && g_probe_geometry.load(std::memory_order_relaxed)) {
                const std::unique_lock lock(g_mutex, std::try_to_lock);
                if (lock && ctx == g_sun_context.load())
                    probe_geometry([&](auto &probe) { probe.observe(ctx, batch, original); });
            }
            if (ctx == expected && g_filter_depth.load(std::memory_order_relaxed)) {
                const std::unique_lock lock(g_mutex, std::try_to_lock);
                if (lock && ctx == g_sun_context.load()) {
                    auto &shadows = g_sized.shadows;
                    if (g_capture_vehicles.load(std::memory_order_relaxed)) {
                        try {
                            g_sized.vehicles.observeAtlas(shadows, static_cast<UINT>(index), count, instances);
                            if (batch.instances && g_sized.vehicles.replace(shadows, batch, original))
                                return true;
                        } catch (...) {
                            g_sized.vehicles.reset();
                            g_sized.vehicleFailed = true;
                            g_capture_vehicles.store(false);
                            log::get()->warn("DXR lab: vehicle capture failed, keeping native vehicles");
                        }
                    }
                    try {
                        if (batch.instances && shadows.depth(batch, original))
                            return true;
                    } catch (...) {
                        shadows.reset();
                        shadows.disabled = true;
                        log::get()->warn(
                            "DXR lab: direct filter unavailable; keeping native casters");
                    }
                }
            }
            ComPtr<ID3D11PixelShader> shader;
            ctx->PSGetShader(&shader, nullptr, nullptr);
            dxr_lab::LightingSlots slots {};
            UINT                   bytes = sizeof(slots);
            if (!shader || FAILED(shader->GetPrivateData(dxr_lab::lighting_id, &bytes, &slots)) ||
                bytes != sizeof(slots)) {
                if (shader && ctx == expected && g_trace_mask.load(std::memory_order_relaxed)) {
                    const std::unique_lock lock(g_mutex, std::try_to_lock);
                    auto &trace = g_sized.maskTrace;
                    if (lock && ctx == g_sun_context.load() && trace.writesLast(ctx)) {
                        original();
                        log::get()->info("DXR lab: extra mask writer PS {} draw {} count {}",
                                         static_cast<void *>(shader.Get()), index, count);
                        trace.copy(ctx, trace.lastOutput.Get(), "extra-writer", trace.lastChannel);
                        return true;
                    }
                }
                return false;
            }
            if (slots.path == dxr_lab::SunPath::blur) {
                if (ctx == expected) {
                    const std::unique_lock lock(g_mutex, std::try_to_lock);
                    if (lock && ctx == g_sun_context.load() && dxr_lab::maskSequence.active &&
                        g_sized.shadows.armed)
                        return g_sized.maskTrace.blur(ctx, slots.probe, original);
                }
                return false;
            }
            if (slots.path == dxr_lab::SunPath::producer && ctx == expected) {
                const std::unique_lock lock(g_mutex, std::try_to_lock);
                if (lock && ctx == g_sun_context.load()) {
                    auto &shadows = g_sized.shadows;
                    if (shadows.armed) {
                        if (!shadows.atlas)
                            return false;
                        ComPtr<ID3D11ShaderResourceView> input;
                        ctx->PSGetShaderResources(slots.probe, 1, &input);
                        if (!input)
                            return false;
                        ComPtr<ID3D11Resource> source, atlas;
                        input->GetResource(&source);
                        shadows.atlas->GetResource(&atlas);
                        if (source != atlas)
                            return false;
                        g_filter_depth.store(false, std::memory_order_relaxed);
                    }
                    shadows.timing.mark(ctx, 2);
                    if (shadows.armed && dxr_lab::mode != dxr_lab::off) {
                        auto &trace = g_sized.maskTrace;
                        ComPtr<ID3D11PixelShader> alternate;
                        UINT length = sizeof(ID3D11PixelShader *);
                        const bool applied = SUCCEEDED(shader->GetPrivateData(dxr_lab::contactId, &length,
                                                             alternate.GetAddressOf())) && alternate;
                        if (applied) {
                            ctx->PSSetShader(alternate.Get(), nullptr, 0);
                            original();
                            ctx->PSSetShader(shader.Get(), nullptr, 0);
                        }
                        if (trace.recording) {
                            if (!applied)
                                original();
                            log::get()->info("DXR lab: traced producer {} bytes t{} contact bypass={}",
                                             slots.size, slots.probe, applied);
                            trace.output(ctx, true);
                            g_trace_mask.store(true, std::memory_order_relaxed);
                            return true;
                        }
                        return applied;
                    }
                }
                return false;
            }
            constexpr std::array                     names {"DrawIndexed",
                                                            "Draw",
                                                            "DrawIndexedInstanced",
                                                            "DrawInstanced"};
            static thread_local std::array<UINT, 32> seen {};
            static thread_local unsigned             used = 0;
            if (used < seen.size() &&
                std::find(seen.begin(), seen.end(), slots.size) == seen.end()) {
                seen[used++] = slots.size;
                log::get()->info("DXR lab: {} bytes ({}) {} count {} on {} immediate context, "
                                 "probe t{}, depth t{}, screen b{}",
                                 slots.size,
                                 slots.path == dxr_lab::SunPath::probeAlpha     ? "probe alpha"
                                 : slots.path == dxr_lab::SunPath::inlineShadow ? "inline CSM"
                                                                                : "other lighting",
                                 names[index],
                                 count,
                                 ctx == expected ? "resolve" : "other",
                                 slots.probe,
                                 slots.depth,
                                 slots.screen);
            }
            if (ctx != expected || slots.path != dxr_lab::SunPath::probeAlpha)
                return false;
            const std::unique_lock lock(g_mutex, std::try_to_lock);
            if (!lock || ctx != g_sun_context.load() || g_method != Upscaler::dlss ||
                g_mode.factor != 1 || !g_sized.depth || dxr_lab::failed)
                return false;
            g_sun_tagged                       = true;
            g_filter_depth.store(false, std::memory_order_relaxed);
            const UINT                       w = g_sized.width, h = g_sized.height;
            ComPtr<ID3D11DeviceContext1>     context;
            ComPtr<ID3D11ShaderResourceView> probe, depth;
            ctx->PSGetShaderResources(slots.probe, 1, &probe);
            ctx->PSGetShaderResources(slots.depth, 1, &depth);
            if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&context))) ||
                !dimensions(probe.Get(), w, h) || !dimensions(depth.Get(), w, h))
                return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC p {}, z {};
            probe->GetDesc(&p);
            depth->GetDesc(&z);
            D3D11_VIEWPORT vp {};
            UINT           n = 1;
            ctx->RSGetViewports(&n, &vp);
            static bool described = false;
            if (!described) {
                log::get()->info(
                    "DXR lab: sun viewport {}x{}, probe format {} dim {}, depth format {} dim {}",
                    vp.Width,
                    vp.Height,
                    UINT(p.Format),
                    UINT(p.ViewDimension),
                    UINT(z.Format),
                    UINT(z.ViewDimension));
                described = true;
            }
            if (n != 1 || vp.Width != w || vp.Height != h || vp.TopLeftX || vp.TopLeftY ||
                p.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
                z.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
                p.Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
                z.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS || p.Texture2D.MostDetailedMip ||
                z.Texture2D.MostDetailedMip)
                return false;
            auto &sun = g_sized.sun;
            if (!sun.prepare) {
                try {
                    sun.init(g_dev.device.Get(), w, h);
                } catch (HRESULT hr) {
                    log::get()->warn("DXR lab: native sun setup failed ({:#x})", unsigned(hr));
                    sun             = {};
                    dxr_lab::failed = true;
                    return false;
                }
                log::get()->info("DXR lab: matched {}x{} deferred sun draw", w, h);
            }
            ComPtr<ID3D11Resource> source;
            probe->GetResource(&source);
            auto &trace = g_sized.maskTrace;
            if (trace.recording) {
                trace.observe(ctx, probe.Get(), "deferred-in", 3);
                trace.captured = dxr_lab::maskSequence.serial;
                trace.recording = false;
                g_trace_mask.store(false, std::memory_order_relaxed);
            }
            auto &shadows = g_sized.shadows;
            shadows.timing.mark(ctx, 3);
            ctx->CopySubresourceRegion(sun.probe.Get(), 0, 0, 0, 0, source.Get(), 0, nullptr);
            auto &vehicles = g_sized.vehicles;
            UINT vertices = g_capture_vehicles.exchange(false) ? vehicles.finish(ctx) : 0;
            if (!sun.dispatch(context.Get(), depth.Get(), w, h, g_self, slots.screen,
                              vehicles.positions(), vertices, &vehicles.batches))
                return false;
            shadows.timing.mark(ctx, 4);
            shadows.timing.vehicleWork(vertices, sun.usedDedup, dxr_lab::showVehicleHits,
                                       dxr_lab::vehicleKnockout);
            if (g_sized.geometry.recording)
                probe_geometry([&](auto &probeData) {
                    probeData.submit(ctx, depth.Get(), sun.depth.Get());
                });
            sun.report(ctx, source.Get(), w, h);
            g_sun_misses = 0;
            ctx->PSSetShaderResources(slots.probe, 1, sun.lighting.GetAddressOf());
            original();
            ctx->PSSetShaderResources(slots.probe, 1, probe.GetAddressOf());
            return true;
        }
#endif

        template<std::size_t Index, class... Args>
        void draw(ID3D11DeviceContext *ctx, UINT count, Args... args) {
            const auto original =
                g_draws[Index].original<void (*)(ID3D11DeviceContext *, UINT, Args...)>();
#ifdef WD_DXR_LAB
            dxr_lab::Batch batch {};
            if constexpr (Index == 2)
                batch = {count, args...};
            if constexpr (Index == 0)
                batch = {count, 1, args..., 0};
            UINT instances = 1;
            if constexpr (Index == 2 || Index == 3)
                instances = std::get<0>(std::tie(args...));
            if (sunlight(ctx, Index, count, batch, instances, [&] { original(ctx, count, args...); }))
                return;
#endif
            if (ctx == g_waiting.load(std::memory_order_relaxed)) {
                const std::scoped_lock lock(g_mutex);
                if (ctx == g_waiting.load() &&
                    output_draw(ctx, [&] { original(ctx, count, args...); })) {
                    return;
                }
            }
            original(ctx, count, args...);
        }

        auto ensure_draw_shaders() -> bool {
            return (g_dev.cs_color || compile("cs_color", g_dev.cs_color)) &&
                   (g_dev.cs_composite || compile("cs_composite", g_dev.cs_composite));
        }

        auto install_draw_hooks(ID3D11DeviceContext *ctx) -> bool {
            auto **vt = *reinterpret_cast<void ***>(ctx);
            auto arm = [&](std::size_t index, int slot, auto detour) {
                return g_draws[index] ||
                       mem::arm_inline(g_draws[index], vt[slot], reinterpret_cast<void *>(detour));
            };
            return arm(0, 12, &draw<0, UINT, INT>) && arm(1, 13, &draw<1, UINT>) &&
                   arm(2, 20, &draw<2, UINT, UINT, INT, UINT>) &&
                   arm(3, 21, &draw<3, UINT, UINT, UINT>);
        }

        auto install_draws(ID3D11DeviceContext *ctx) -> bool {
            if (!ensure_draw_shaders())
                return false;
            return install_draw_hooks(ctx) || fail("could not hook the output scaling draw");
        }

        // TXAA's resolve, run with DLAA instead. With inputs_only (DLAA off) it
        // just builds depth and motion vectors for frame generation and returns
        // false, leaving the resolve to TXAA.
        auto run(ID3D11DeviceContext      *ctx,
                 ID3D11RenderTargetView   *dst,
                 ID3D11ShaderResourceView *msaa,
                 ID3D11ShaderResourceView *depth,
                 const float              *mvp_current,
                 const float              *mvp_prior,
                 bool                      inputs_only) -> bool {
            const bool late_colour = !inputs_only && !dst && g_mode.factor > 1;
            if ((!inputs_only && !late_colour && !msaa) ||
                depth == nullptr || mvp_current == nullptr || mvp_prior == nullptr) {
                return false; // not something we can handle; TXAA gets this call
            }
            if (ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
                return fail("TXAA runs on a deferred context, which DLSS cannot use");
            }

            ComPtr<ID3D11Device> device;
            ctx->GetDevice(&device);
            if (device.Get() != g_dev.device.Get()) {
                if (g_dev.device) {
                    return fail("the game switched D3D11 devices");
                }
                if (!init_device(device.Get())) {
                    g_dev = {};
                    return false;
                }
            }

            // Standalone SR reads colour later from the post-effect draw, so
            // it only needs the same depth and motion inputs as FG here.
            if (inputs_only || late_colour)
                msaa = depth;
            ComPtr<ID3D11Resource>  msaa_res;
            ComPtr<ID3D11Texture2D> msaa_tex;
            msaa->GetResource(&msaa_res);
            if (FAILED(msaa_res.As(&msaa_tex))) {
                return fail("TXAA colour input is not a 2D texture");
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC msaa_view {};
            msaa->GetDesc(&msaa_view);
            D3D11_TEXTURE2D_DESC msaa_desc {};
            msaa_tex->GetDesc(&msaa_desc);

            // Output: TXAA's render target.
            ComPtr<ID3D11Resource>  dst_res;
            ComPtr<ID3D11Texture2D> dst_tex;
            D3D11_TEXTURE2D_DESC          dst_desc = msaa_desc;
            D3D11_RENDER_TARGET_VIEW_DESC dst_view {};
            if (inputs_only) {
                dst_view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                dst_view.Format = msaa_view.Format = DXGI_FORMAT_UNKNOWN;
            } else if (late_colour) {
                dst_view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                dst_view.Format = msaa_view.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            } else if (!dst) {
                // The standalone render job resolves the single-sample scene in place.
                if (msaa_desc.SampleDesc.Count != 1 ||
                    msaa_view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
                    return false;
                dst_tex                = msaa_tex;
                dst_view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                dst_view.Format        = msaa_view.Format;
            } else {
                dst->GetResource(&dst_res);
                if (FAILED(dst_res.As(&dst_tex)))
                    return fail("TXAA output is not a 2D texture");
                dst_tex->GetDesc(&dst_desc);
                dst->GetDesc(&dst_view);
            }
            UINT dst_mip   = 0;
            UINT dst_slice = 0;
            if (dst_view.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D) {
                dst_mip = dst_view.Texture2D.MipSlice;
            } else if (dst_view.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY) {
                dst_mip   = dst_view.Texture2DArray.MipSlice;
                dst_slice = dst_view.Texture2DArray.FirstArraySlice;
            } else {
                return fail(std::format("unexpected TXAA output view dimension {}",
                                        static_cast<int>(dst_view.ViewDimension)));
            }
            const UINT dst_sub = D3D11CalcSubresource(dst_mip, dst_slice, dst_desc.MipLevels);

            // Depth: MSAA or single-sample, read through its view.
            D3D11_SHADER_RESOURCE_VIEW_DESC depth_view {};
            depth->GetDesc(&depth_view);
            const bool depth_ms = depth_view.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS;
            if (!depth_ms && depth_view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) {
                return fail(std::format("unexpected TXAA depth view dimension {}",
                                        static_cast<int>(depth_view.ViewDimension)));
            }

            const UINT w     = msaa_desc.Width;
            const UINT h     = msaa_desc.Height;
            const UINT dst_w = (std::max)(1U, dst_desc.Width >> dst_mip);
            const UINT dst_h = (std::max)(1U, dst_desc.Height >> dst_mip);
            if (dst_w != w || dst_h != h) {
                return fail(
                    std::format("colour is {}x{} but the output is {}x{}", w, h, dst_w, dst_h));
            }
            // The game now and then resolves a small side view (128x128) through
            // TXAA; giving it DLSS would rebuild the main feature twice. Leave
            // anything that small to TXAA.
            if (w < kMinDlaaSize || h < kMinDlaaSize) {
                if (!g_small_logged) {
                    g_small_logged = true;
                    log::get()->info("DLAA: leaving a {}x{} TXAA resolve to TXAA", w, h);
                }
                return false;
            }
            // The first full-size resolve usually belongs to the startup menu.
            // Pay the driver startup cost here, before waiting for a world camera.
            // Keep DLSS feature creation and temporal history tied to real scene inputs.
            if (!inputs_only && g_method == Upscaler::dlss && !g_dev.ngx_init) {
                StateScope scope(ctx);
                if (!init_ngx(device.Get())) {
                    g_ngx_failed.store(true);
                    return false;
                }
            }
            const bool upscale = !inputs_only && g_mode.factor > 1;
            const auto display = g_display.load();
            const UINT tw      = upscale ? static_cast<UINT>(display >> 32) : w;
            const UINT th      = upscale ? static_cast<UINT>(display) : h;
            if (upscale) {
                // Menus and loading screens supply an identity camera. They
                // have no temporal resolve, so keep their entire view native.
                // Accept both sizes while the next viewport is being built.
                const bool scaled = std::abs(float(w) - float(tw) / g_mode.factor) <= 2 &&
                                    std::abs(float(h) - float(th) / g_mode.factor) <= 2;
                if (!scaled && (w != tw || h != th))
                    return false;
                if (!ensure_draw_shaders())
                    return false;
                const bool active = far_depth(mvp_current) >= 0;
                // Loading can alternate between a perspective and an identity
                // camera. Don't rebuild the scene targets on every other frame.
                if (active == g_scene_active.load()) {
                    g_camera_changes = 0;
                } else if (++g_camera_changes == 4) {
                    g_camera_changes = 0;
                    g_scene_active.store(active);
                    log::get()->info("Upscaling: {} at {}x{}",
                                     active ? "scene camera detected" : "returning to native menu",
                                     tw,
                                     th);
                }
                if (!active || !scaled || !g_scene_active.load()) {
                    g_waiting.store(nullptr);
                    g_have_last = false;
                    g_last_resolve_tick.store(0);
                    if (!active && !g_described) {
                        log::get()->info("Upscaling: native menu {}x{}", w, h);
                        g_described = true;
                        if (d3d12_sr() && !scaled) {
                            // Scaled colour is LDR. Allow for viewport rounding;
                            // both providers recheck the actual depth mode and size.
                            fsr_sr::Frame sizes {};
                            const bool xess = g_method == Upscaler::xess;
                            const UINT margin = xess ? 0 : 2;
                            sizes.width = static_cast<UINT>(float(tw) / g_mode.factor) + margin;
                            sizes.height = static_cast<UINT>(float(th) / g_mode.factor) + margin;
                            sizes.output_width = tw;
                            sizes.output_height = th;
                            sizes.hdr = false;
                            sizes.inverted = hooks::registry().config<Tag>().depth_inverted.get() == 1;
                            fsr_sr::warmup(ctx, sizes, xess ? xess_sr::ensure_context : nullptr);
                        }
                    }
                    return false;
                }
            }
            // The main view resolves every frame. Another size while it is still
            // running is a side view (seen at 1024x512 in play); taking it would
            // rebuild the main feature, and a failure there ends DLAA for the
            // session. A new size is adopted once the old one has stopped, as
            // after a resolution change.
            const ULONGLONG now = GetTickCount64();
            if (g_sized.depth && (w != g_sized.width || h != g_sized.height) &&
                now - g_main_seen_ms < kMainViewGraceMs) {
                if (g_side_logged != std::pair {w, h}) {
                    g_side_logged = {w, h};
                    log::get()->info("DLAA: leaving a {}x{} side-view resolve to TXAA (main view {}x{})",
                                     w, h, g_sized.width, g_sized.height);
                }
                return false;
            }
            g_main_seen_ms = now;

            if ((inputs_only || !dst || d3d12_sr()) && far_depth(mvp_current) < 0)
                return false;
            if (!g_described && !inputs_only) {
                g_described = true;
                ComPtr<ID3D11Resource>  depth_res;
                ComPtr<ID3D11Texture2D> depth_tex;
                depth->GetResource(&depth_res);
                D3D11_TEXTURE2D_DESC depth_desc {};
                if (SUCCEEDED(depth_res.As(&depth_tex))) {
                    depth_tex->GetDesc(&depth_desc);
                }
                log::get()->info(
                    "DLAA: TXAA inputs: colour {}x{} x{} format {} (view {}), depth {}x{} x{} format {} "
                    "(view {}, {}), output format {} (view {})",
                    w,
                    h,
                    msaa_desc.SampleDesc.Count,
                    static_cast<int>(msaa_desc.Format),
                    static_cast<int>(msaa_view.Format),
                    depth_desc.Width,
                    depth_desc.Height,
                    depth_desc.SampleDesc.Count,
                    static_cast<int>(depth_desc.Format),
                    static_cast<int>(depth_view.Format),
                    depth_ms ? "MSAA" : "single-sample",
                    static_cast<int>(dst_desc.Format),
                    static_cast<int>(dst_view.Format));
            }
            // The first real camera (menus and loads pass identity matrices).
            if (!g_matrices_logged && far_depth(mvp_current) >= 0.0) {
                g_matrices_logged = true;
                log_matrix("current view-projection", mvp_current);
                log_matrix("previous view-projection", mvp_prior);
            }

            StateScope scope(ctx);
            const bool missed = g_waiting.exchange(nullptr) != nullptr && !g_pending.native_capture;
            static unsigned misses = 0;
            misses                 = missed ? misses + 1 : 0;
            if (misses >= 60)
                return fail("no matching output scaling draw for 60 frames");
            if (upscale && !install_draws(ctx))
                return false;
            if (!ensure_sized(w, h, tw, th, msaa_view.Format, dst_view.Format)) {
                return false;
            }

            const auto &cfg = hooks::registry().config<Tag>();

            // Camera reprojection: current NDC -> previous clip space, from the
            // unjittered matrices so motion vectors carry no jitter.
            const Unjittered cur_u   = unjitter(mvp_current);
            const Unjittered prior_u = unjitter(mvp_prior);
            Mat4             cur_inv {};
            if (!invert(to_mat(cur_u.m.data()), cur_inv)) {
                return false; // degenerate camera this frame; let TXAA have it
            }
            const Mat4 reproj = mul(to_mat(prior_u.m.data()), cur_inv);

            // Jitter of this frame in pixels (+x right, +y down), as DLSS wants it.
            const float jitter_x = cur_u.ox * static_cast<float>(w) * 0.5F;
            const float jitter_y = -cur_u.oy * static_cast<float>(h) * 0.5F;
            g_jit_width.store(w, std::memory_order_relaxed);
            g_jit_height.store(h, std::memory_order_relaxed);
            if (g_jit_logged < 8 && (jitter_x != 0.0F || jitter_y != 0.0F)) {
                ++g_jit_logged;
                log::get()->info("DLAA: jitter in frame {:+.4f}, {:+.4f} px", jitter_x, jitter_y);
            }

            bool depth_inverted = cfg.depth_inverted.get() == 1;
            if (cfg.depth_inverted.get() < 0) {
                if (g_auto_inverted < 0) {
                    const double z = far_depth(mvp_current);
                    if (z < 0.0) {
                        return false; // no camera direction this frame
                    }
                    g_auto_inverted = z < 0.5 ? 1 : 0;
                    log::get()->info("DLAA: far depth {:.4f}, depth buffer is {}",
                                     z,
                                     g_auto_inverted != 0 ? "reversed" : "normal");
                }
                depth_inverted = g_auto_inverted != 0;
            }

            std::array<float, 16> cur_copy {};
            std::memcpy(cur_copy.data(), mvp_current, sizeof(cur_copy));

            if (!inputs_only && d3d12_sr()) {
                g_sr_camera = cur_u.m;
                g_sr_inverted = depth_inverted;
            } else if (!inputs_only && !ensure_feature(ctx, cfg.preset.get(), depth_inverted)) {
                g_ngx_failed.store(true);
                return false;
            }
            // DLSS history carries over only while each frame's prior camera is
            // exactly the previous frame's current one (cuts, loads, toggles).
            const bool reset =
                missed || !g_have_last ||
                std::memcmp(mvp_prior, g_last_current.data(), sizeof(g_last_current)) != 0;

            if (inputs_only || upscale) {
                // no colour needed
            } else if (msaa_desc.SampleDesc.Count > 1) {
                ctx->ResolveSubresource(g_sized.color.Get(), 0, msaa_tex.Get(), 0, msaa_view.Format);
            } else {
                ctx->CopySubresourceRegion(g_sized.color.Get(),
                                           0,
                                           0,
                                           0,
                                           0,
                                           msaa_tex.Get(),
                                           0,
                                           nullptr);
            }

            Constants k {};
            for (std::size_t i = 0; i < 16; ++i) {
                k.reproj.at(i) = static_cast<float>(reproj.at(i));
            }
            k.size        = {static_cast<float>(w), static_cast<float>(h)};
            k.depth_scale = cfg.depth_scale.get();
            k.depth_bias  = cfg.depth_bias.get();

            // Object motion from the game's velocity target. Its values come
            // from jittered matrices, so they carry this frame's jitter minus
            // the previous frame's; the prior matrix TXAA gets is that frame's
            // jittered one, so both offsets are read from the matrices.
            ComPtr<ID3D11Texture2D>         vel_tex;
            D3D11_SHADER_RESOURCE_VIEW_DESC vel_view {};
            D3D11_TEXTURE2D_DESC            vel_desc {};
            VelocityInput                   vel {};
            if (cfg.object_motion.get()) {
                vel = velocity_input(w, h, vel_tex, vel_view, vel_desc);
            }
            if (vel.mode != g_vel_mode_logged) {
                g_vel_mode_logged = vel.mode;
                log::get()->info("DLAA: object motion vectors {}",
                                 vel.mode == 0   ? "off (camera motion only)"
                                 : vel.mode == 1 ? "on (game velocity target)"
                                                 : "on (game velocity target, MSAA)");
            }
            const float prior_jx = prior_u.ox * static_cast<float>(w) * 0.5F;
            const float prior_jy = -prior_u.oy * static_cast<float>(h) * 0.5F;
            k.jitter_delta       = {jitter_x - prior_jx, jitter_y - prior_jy};
            k.vel_mode           = vel.mode;
            D3D11_MAPPED_SUBRESOURCE mapped {};
            if (FAILED(ctx->Map(g_dev.constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                return fail("mapping the constant buffer failed");
            }
            std::memcpy(mapped.pData, &k, sizeof(k));
            ctx->Unmap(g_dev.constants.Get(), 0);

            const UINT    groups_x = (w + 7) / 8;
            const UINT    groups_y = (h + 7) / 8;
            ID3D11Buffer *cb       = g_dev.constants.Get();
            ctx->CSSetConstantBuffers(0, 1, &cb);

            {
                // Depth into our single-sample R32 texture (DLSS wants it that way).
                std::array<ID3D11ShaderResourceView *, 2>  srvs {depth_ms ? nullptr : depth,
                                                                 depth_ms ? depth : nullptr};
                std::array<ID3D11UnorderedAccessView *, 2> uavs {nullptr, g_sized.depth_uav.Get()};
                ctx->CSSetShader(depth_ms ? g_dev.cs_depth_ms.Get() : g_dev.cs_depth.Get(),
                                 nullptr,
                                 0);
                ctx->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
                ctx->CSSetUnorderedAccessViews(0,
                                               static_cast<UINT>(uavs.size()),
                                               uavs.data(),
                                               nullptr);
                ctx->Dispatch(groups_x, groups_y, 1);
                clear_cs(ctx);
            }

            {
                std::array<ID3D11ShaderResourceView *, 4> srvs {g_sized.depth_srv.Get(),
                                                                nullptr,
                                                                vel.mode == 1 ? vel.srv : nullptr,
                                                                vel.mode == 2 ? vel.srv : nullptr};
                ID3D11UnorderedAccessView                *uav = g_sized.mv_uav.Get();
                ctx->CSSetShader(g_dev.cs_motion.Get(), nullptr, 0);
                ctx->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
                ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
                ctx->Dispatch(groups_x, groups_y, 1);
                clear_cs(ctx);
            }

            if (proxy_present::wants_inputs()) {
                streamline_fg::Camera camera;
                camera.view_proj      = cur_u.m;
                camera.reproj         = reproj;
                camera.jitter_x       = jitter_x;
                camera.jitter_y       = jitter_y;
                camera.depth_inverted = depth_inverted;
                camera.reset          = reset;
                proxy_present::submit_inputs(
                    ctx, g_sized.depth.Get(), g_sized.mv.Get(), w, h, camera);
                if (!upscale &&
                    standalone_fg() &&
                    install_draws(ctx)) {
                    g_pending = {0, 0, false, false, true};
                    g_waiting.store(ctx);
                }
            }
            if (inputs_only) {
                g_last_current = cur_copy;
                g_have_last    = true;
                return false;
            }

            velocity_probe(ctx,
                           depth,
                           w,
                           h,
                           mvp_current,
                           mvp_prior,
                           jitter_x,
                           jitter_y,
                           cfg.velocity_dump.get());

            if (upscale) {
                if (!late_colour && msaa_desc.SampleDesc.Count > 1) {
                    ctx->ResolveSubresource(dst_tex.Get(),
                                            dst_sub,
                                            msaa_tex.Get(),
                                            0,
                                            msaa_view.Format);
                } else if (!late_colour && dst_tex.Get() != msaa_tex.Get()) {
                    ctx->CopySubresourceRegion(dst_tex.Get(),
                                               dst_sub,
                                               0,
                                               0,
                                               0,
                                               msaa_tex.Get(),
                                               0,
                                               nullptr);
                }
                g_pending = {jitter_x, jitter_y, reset};
                g_waiting.store(ctx);
                g_last_current = cur_copy;
                g_have_last    = true;
                return true;
            }
#ifdef WD_DXR_LAB
            // Both modes filter the same building instances upstream so the
            // comparison changes only the angular sampling of the sun.
            g_sized.shadows.timing.finish();
            g_trace_mask.store(false, std::memory_order_relaxed);
            const bool arm_sun = g_method == Upscaler::dlss && far_depth(mvp_current) >= 0;
            g_probe_geometry.store(false, std::memory_order_relaxed);
            g_capture_vehicles.store(false, std::memory_order_relaxed);
            if (arm_sun)
                log_sun_frame_time();
            g_filter_depth.store(false, std::memory_order_relaxed);
            if (g_sized.shadows.armed)
                g_sized.shadows.report_frame();
            g_sized.shadows.reset();
            if (!g_sun_context.exchange(nullptr)) {
                g_sun_misses = 0;
                g_sun_tagged = false;
                g_sun_draws.store(0);
            }
            if (arm_sun) {
                dxr_lab::update_mode();
                g_sized.maskTrace.begin(ctx);
                g_sized.shadows.timing.begin(ctx, dxr_lab::mode);
            }
#endif
            if (!evaluate(ctx, jitter_x, jitter_y, reset))
                return false;
#ifdef WD_DXR_LAB
            if (arm_sun && dxr_lab::mode != dxr_lab::off && !dxr_lab::failed) {
                if (install_draw_hooks(ctx)) {
                    dxr_lab::Constants camera {};
                    if (!g_sun_misses && g_sized.sun.can_filter()) {
                        if (dxr_lab::dynamicEnabled() && !g_sized.vehicleFailed && g_sized.sun.pack &&
                            dxr_lab::active && dxr_lab::active->vehicles.vertices()) {
                            g_sized.vehicles.begin(ctx, w, h);
                            g_capture_vehicles.store(true, std::memory_order_relaxed);
                        }
                        probe_geometry([&](auto &probe) { probe.begin(ctx, w, h); });
                    }
                    if (!g_sun_misses && g_sized.sun.can_filter() &&
                        dxr_lab::camera(mvp_current, camera)) {
                        try {
                            g_sized.shadows.prepare(ctx, w, h, camera);
                            g_filter_depth.store(g_sized.shadows.armed, std::memory_order_relaxed);
                        } catch (...) {
                            g_sized.shadows.disabled=true;
                            log::get()->warn("DXR lab: caster filtering unsupported; using original probe");
                        }
                    }
                    g_sun_context.store(ctx);
                    if (++g_sun_misses == 120)
                        log::get()->warn("DXR lab: no native integration in 120 frames ({} draws, {})",
                                         g_sun_draws.load(),
                                         g_sun_tagged ? "incompatible draw inputs"
                                                      : "no tagged immediate sun draw");
                } else {
                    log::get()->warn("DXR lab: could not hook deferred Draw; keeping native sun");
                    dxr_lab::failed = true;
                }
            }
#endif

            ctx->CopySubresourceRegion(dst_tex.Get(),
                                       dst_sub,
                                       0,
                                       0,
                                       0,
                                       g_sized.out.Get(),
                                       0,
                                       nullptr);

            g_last_current = cur_copy;
            g_have_last    = true;
            if (!g_announced) {
                g_announced = true;
                log::get()->info("Upscaling: native AA active at {}x{}", w, h);
            }
            return true;
        }

        void reset_resolve() {
#ifdef WD_DXR_LAB
            g_sun_context.store(nullptr);
            dxr_lab::game_light.clear();
            dxr_lab::shutdown();
#endif
            g_waiting.store(nullptr);
            g_pending = {};
            g_announced = false;
            g_described = false;
            g_scene_active.store(false);
            g_camera_changes = 0;
            g_main_seen_ms = 0;
            g_last_resolve_tick.store(0);
            g_jit_index.store(0);
            g_auto_inverted = -1;
            if (d3d12_sr()) {
                fsr_sr::shutdown();
                xess_sr::shutdown();
            }
            release_feature();
            release_sized();
            g_have_last = false;
        }

        // Consume watcher requests only at a render job boundary. Never tear
        // down a provider between its depth pass and its deferred colour draw.
        void apply_selection() {
            const auto next = g_requested.load();
            if (next == g_applied.load())
                return;
            reset_resolve();
            g_method = next.method;
            g_mode = settings(next.mode);
            g_mode.factor = sr_factor(next);
            g_failed.store(false);
            g_ngx_failed.store(false);
            g_applied.store(next);
            const char *provider = g_method == Upscaler::dlss ? "DLSS"
                                 : g_method == Upscaler::fsr  ? "FSR"
                                 : g_method == Upscaler::xess ? "XeSS"
                                                              : "Off";
            log::get()->info("Upscaling: {} selected (scale {:.3f})", provider, g_mode.factor);
        }

        auto caller_in_txaa(void *ret) -> bool {
            HMODULE mod = nullptr;
            return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                          GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                      static_cast<LPCWSTR>(ret),
                                      &mod) &&
                   mod == g_txaa;
        }

        auto detour_resolve(void                     *txaa_ctx,
                            ID3D11DeviceContext      *dx_ctx,
                            ID3D11RenderTargetView   *dst,
                            ID3D11ShaderResourceView *msaa,
                            ID3D11ShaderResourceView *depth,
                            ID3D11ShaderResourceView *feed,
                            std::uint32_t             mode,
                            float                     width,
                            float                     height,
                            float                     depth1,
                            float                     depth2,
                            float                     motion1,
                            float                     motion2,
                            const float              *mvp_current,
                            const float              *mvp_prior) -> std::uint32_t {
            // TxaaOpenDX resolves a 16x16 test image through this same export.
            if (!caller_in_txaa(_ReturnAddress())) {
                const std::scoped_lock lock(g_mutex);
                apply_selection();
                if (g_method != Upscaler::off && !g_failed.load()) {
                    if (run(dx_ctx, dst, msaa, depth, mvp_current, mvp_prior, false))
                        return 0; // TXAA_RETURN_OK
                } else if (proxy_present::wants_inputs() && (!g_failed.load() || g_ngx_failed.load())) {
                    run(dx_ctx, dst, msaa, depth, mvp_current, mvp_prior, true);
                }
            }
            // Our in-place single-sample job must never reach NVIDIA TXAA's
            // MSAA-only resolve, including startup frames and DLSS failures.
            if (msaa != nullptr && dst != nullptr) {
                ComPtr<ID3D11Resource>  input, output;
                ComPtr<ID3D11Texture2D> texture;
                msaa->GetResource(&input);
                dst->GetResource(&output);
                if (input.Get() == output.Get() && SUCCEEDED(input.As(&texture))) {
                    D3D11_TEXTURE2D_DESC desc {};
                    texture->GetDesc(&desc);
                    if (desc.SampleDesc.Count == 1) {
                        return 0; // leave the original scene intact
                    }
                }
            }
            return g_resolve.unsafe_call<std::uint32_t>(txaa_ctx,
                                                        dx_ctx,
                                                        dst,
                                                        msaa,
                                                        depth,
                                                        feed,
                                                        mode,
                                                        width,
                                                        height,
                                                        depth1,
                                                        depth2,
                                                        motion1,
                                                        motion2,
                                                        mvp_current,
                                                        mvp_prior);
        }

        // NoMsaa uses WD's existing render-thread job, with the single-sample
        // scene as both input and destination. run() first copies that input.
        safetyhook::InlineHook g_msaa_mode, g_resolve_stage, g_txaa_params;
        using ResolveJob = std::uintptr_t (*)(
            std::uintptr_t, void *, void *, unsigned, void *, unsigned char, char, char, void *);
        ResolveJob g_resolve_job   = nullptr;
        safetyhook::InlineHook g_execute_resolve;
        // The direct and queued paths of CTextureResolveJob both call this
        // executor. Use a private marker instead of depending on a TXAA context.
        // The final flag skips TXAA setup in the job constructor.
        std::byte g_input_marker {};
        // Both direct and queued jobs preserve the full 32-bit subresource
        // index. A private tag lets us pass the real colour handle as source.
        constexpr unsigned kSrJob = 0x53520001U;
        void               execute_resolve(void         *source,
                                           void         *depth,
                                           unsigned      index,
                                           void         *velocity,
                                           unsigned char a,
                                           char          b,
                                           char          c,
                                           std::byte    *params,
                                           void         *renderer) {
            const bool sr = index == kSrJob && c == 1;
            if (!sr && source != &g_input_marker) {
                // Returning to the game's MSAA can bypass the marker job.
                if (g_requested.load() != g_applied.load()) {
                    const std::scoped_lock lock(g_mutex);
                    apply_selection();
                }
                g_execute_resolve
                    .unsafe_call<void>(source, depth, index, velocity, a, b, c, params, renderer);
                return;
            }
            const std::scoped_lock lock(g_mutex);
            apply_selection();
            const bool resolve = sr && !g_failed.load() && g_method != Upscaler::off;
            if ((!resolve && !proxy_present::wants_inputs()) ||
                (g_failed.load() && !g_ngx_failed.load()))
                return;
            auto *srv = read_engine_srv(depth);
            if (!srv)
                return;
            ComPtr<ID3D11Device>        device;
            ComPtr<ID3D11DeviceContext> ctx;
            srv->GetDevice(&device);
            device->GetImmediateContext(&ctx);
            g_velocity_handle.store(velocity);
            g_depth_handle.store(depth);
            auto *colour = resolve && g_mode.factor == 1 ? scene_srv(source) : nullptr;
            if (resolve && g_mode.factor == 1 && !colour) {
                fail("native scene colour unavailable");
                return;
            }
            run(ctx.Get(),
                nullptr,
                colour,
                srv,
                reinterpret_cast<const float *>(params + 16),
                reinterpret_cast<const float *>(params + 80),
                !resolve);
        }
        bool g_no_msaa_ready = false;

        auto no_msaa() -> bool {
            const auto selection = g_requested.load();
            return g_no_msaa_ready && wants_scene_resolve(selection, selection != g_applied.load()) &&
                   hooks::registry().config<Tag>().no_msaa.get();
        }

        auto detour_msaa_mode(std::byte *settings) -> unsigned {
            if (no_msaa()) {
                return 0; // engine's ordinary non-MSAA target/shader path
            }
            return g_msaa_mode.unsafe_call<unsigned>(settings);
        }

        auto detour_txaa_params(std::byte *params, char enabled, int samples, void *view)
            -> std::uintptr_t {
            const auto result =
                g_txaa_params.unsafe_call<std::uintptr_t>(params, enabled, samples, view);
            if (no_msaa() && enabled && samples == 1 &&
                **reinterpret_cast<std::uintptr_t **>(params + 176) != 0) {
                params[0] = std::byte {1};
            }
            return result;
        }

        void detour_resolve_stage(std::uintptr_t *renderer, std::byte *frame) {
            const auto selection = g_requested.load();
            const bool changing = selection != g_applied.load();
            const bool sr = wants_scene_resolve(selection, changing);
            // Queue one inputs-only marker even when switching to Off without FG.
            if (changing || sr || proxy_present::wants_inputs()) {
                g_velocity_handle.store(*reinterpret_cast<void **>(frame + 280),
                                        std::memory_order_relaxed);
                auto *params = reinterpret_cast<std::byte *>(renderer[692]);
                auto *depth  = *reinterpret_cast<void **>(frame + 40);
                if (g_execute_resolve && params && depth && params[0] == std::byte {0} &&
                    frame[9] == std::byte {0}) {
                    auto *colour = *reinterpret_cast<void **>(frame + 32);
                    const bool in_place = sr && colour && frame[10] == std::byte {0};
                    g_resolve_job(renderer[630],
                                  in_place ? colour : &g_input_marker,
                                  depth,
                                  in_place ? kSrJob : 0,
                                  *reinterpret_cast<void **>(frame + 280),
                                  0,
                                  0,
                                  1,
                                  params);
                }
            }
            if (no_msaa() && frame[9] == std::byte {0} && frame[10] == std::byte {0}) {
                auto *params = reinterpret_cast<std::byte *>(renderer[692]);
                auto *colour = *reinterpret_cast<void **>(frame + 32);
                auto *depth  = *reinterpret_cast<void **>(frame + 40);
                g_depth_handle.store(depth, std::memory_order_relaxed);
                g_velocity_handle.store(*reinterpret_cast<void **>(frame + 280),
                                        std::memory_order_relaxed);
                if (params != nullptr && params[0] != std::byte {0} && colour != nullptr &&
                    depth != nullptr && *reinterpret_cast<unsigned *>(params + 4) == 1) {
                    *reinterpret_cast<void **>(params + 160) = depth;
                    g_resolve_job(renderer[630], colour, nullptr, 0, colour, 1, 0, 0, params);
                    return;
                }
            }
            g_resolve_stage.unsafe_call<void>(renderer, frame);
        }
        // The game closes TXAA when the AA mode or resolution changes; drop the
        // size-dependent objects with it. NGX itself stays initialised.
        void detour_close(void *txaa_ctx) {
            {
                const std::scoped_lock lock(g_mutex);
                reset_resolve();
            }
            g_close.unsafe_call<void>(txaa_ctx);
        }

        auto arm(safetyhook::InlineHook &slot, const char *export_name, void *detour) -> bool {
            auto *target = reinterpret_cast<void *>(GetProcAddress(g_txaa, export_name));
            if (target == nullptr) {
                log::get()->error("DLAA: {} not exported", export_name);
                return false;
            }
            if (!mem::arm_inline(slot, target, detour)) {
                log::get()->error("DLAA: failed to hook {}", export_name);
                return false;
            }
            return true;
        }
    } // namespace

    void HookTraits<Tag>::end_native_capture() {
        // No HUD, or a different output pass: don't inspect next frame's scene draws.
        if (g_waiting.load() && g_pending.native_capture)
            g_waiting.store(nullptr);
    }

    void HookTraits<Tag>::reload() {
        const auto &cfg = hooks::registry().config<Tag>();
        auto mode = cfg.selected_mode();
        if (mode != DlssMode::off && mode != DlssMode::native && !g_density_hook) {
            log::get()->warn(
                "Upscaling: scene scaling or jitter unavailable, keeping native resolution");
            mode = DlssMode::native;
        }
        g_requested.store({mode == DlssMode::off ? Upscaler::off : cfg.method.get(), mode});
    }

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        // Imported by Disrupt_b64.dll, so normally loaded already; the game
        // would load the same file from its bin folder otherwise.
        g_txaa = GetModuleHandleW(L"GFSDK_TXAA.win64.dll");
        if (g_txaa == nullptr) {
            g_txaa = LoadLibraryW(L"GFSDK_TXAA.win64.dll");
        }
        if (g_txaa == nullptr) {
            log::get()->error("DLAA: GFSDK_TXAA.win64.dll could not be loaded");
            return false;
        }
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&detour_close),
                           &g_self);

        if (!arm(g_resolve, "TxaaResolveDX", reinterpret_cast<void *>(&detour_resolve)) ||
            !arm(g_close, "TxaaCloseDX", reinterpret_cast<void *>(&detour_close))) {
            g_resolve.reset();
            g_close.reset();
            return false;
        }
        if (addrs.msaa_mode && addrs.resolve_stage && addrs.resolve_job && addrs.txaa_params) {
            g_resolve_job = reinterpret_cast<ResolveJob>(*addrs.resolve_job);
            const bool armed = mem::arm_inline(g_msaa_mode,
                                               reinterpret_cast<void *>(*addrs.msaa_mode),
                                               reinterpret_cast<void *>(&detour_msaa_mode)) &&
                               mem::arm_inline(g_resolve_stage,
                                               reinterpret_cast<void *>(*addrs.resolve_stage),
                                               reinterpret_cast<void *>(&detour_resolve_stage)) &&
                               mem::arm_inline(g_txaa_params,
                                               reinterpret_cast<void *>(*addrs.txaa_params),
                                               reinterpret_cast<void *>(&detour_txaa_params));
            if (armed) {
                g_no_msaa_ready = true;
                if (addrs.execute_resolve &&
                    mem::arm_inline(g_execute_resolve,
                                    reinterpret_cast<void *>(*addrs.execute_resolve),
                                    reinterpret_cast<void *>(&execute_resolve))) {
                    log::get()->info("Standalone render-thread resolve installed");
                }
                log::get()->info(
                    "DLAA: NoMsaa hooks ready (single-sample scene, queued own resolve)");
            } else {
                g_txaa_params.reset();
                g_resolve_stage.reset();
                g_msaa_mode.reset();
                log::get()->warn("DLAA: NoMsaa hooks failed; retaining MSAA");
            }
        } else {
            log::get()->warn("DLAA: NoMsaa patterns missing; retaining MSAA");
        }
        if (!g_execute_resolve) {
            g_failed.store(true);
            log::get()->error("Upscaling: standalone resolve unavailable, keeping native rendering");
            return false;
        }
        if (addrs.velocity_gate) {
            auto hook = mem::make_hook<VelocityGate>(*addrs.velocity_gate);
            if (hook)
                g_velocity_gate = std::move(*hook);
        }
        if (!g_velocity_gate)
            log::get()->warn("Upscaling: velocity hook unavailable, using game motion settings");
#ifdef WD_DXR_LAB
        // LightData writer, before mov r12,r9. The engine copies r8+14h..1Ch
        // into LightDirection at rdi+100h. r9+8 identifies directional lights.
        auto light = patterns::find_unique(
            "DXR_LIGHT_DATA",
            "4D 8B E1 49 09 02 41 8B 40 08 89 87 E0 00 00 00 41 8B 40 0C 89 87 E4 00 00 00 "
            "41 8B 40 10 89 87 E8 00 00 00 48 0F BF 87 F0 00 00 00 0F B6 8F F2 00 00 00 "
            "48 2B D0 8B C3 48 D3 E0 48 09 02 41 8B 40 14 48 8D 97 10 01 00 00 89 87 00 01 "
            "00 00 41 8B 40 18 89 87 04 01 00 00 41 8B 40 1C 89 87 08 01 00 00",
            0);
        if (light) {
            auto hook = mem::make_hook<CaptureSun>(*light);
            if (hook) {
                g_light_data = std::move(*hook);
                log::get()->info("DXR lab: game directional light hook installed");
            } else {
                log::get()->warn("DXR lab: light hook unavailable: {}", hook.error());
            }
        } else {
            log::get()->warn("DXR lab: {}", light.error());
        }
#endif
        // All three are needed: setup also builds the FireUi camera, which
        // must stay unjittered. A missing hook leaves DLAA unjittered.
        const bool hbao_ready = hbao_jitter::install(&jitter_wanted);
        if (!hbao_ready) {
            log::get()->warn("DLAA: HBAO+ input hook unavailable; running without camera jitter");
        }
        if (hbao_ready && addrs.camera_projection_built.has_value() &&
            addrs.scene_camera_setup.has_value() && addrs.scene_camera_build.has_value()) {
            if (mem::arm_inline(g_scene_camera_hook,
                                reinterpret_cast<void *>(*addrs.scene_camera_setup),
                                reinterpret_cast<void *>(&detour_scene_camera_setup))) {
                auto select_hook    = mem::make_hook<SelectSceneCamera>(*addrs.scene_camera_build);
                if (select_hook) {
                    g_scene_build_hook = std::move(*select_hook);
                    auto hook = mem::make_hook<JitterProjection>(*addrs.camera_projection_built);
                    if (hook) {
                        g_proj_hook = std::move(*hook);
                    } else {
                        g_scene_build_hook.reset();
                        g_scene_camera_hook.reset();
                        log::get()->warn(
                            "DLAA: camera jitter hook failed ({}); running without jitter",
                            hook.error());
                    }
                } else {
                    g_scene_camera_hook.reset();
                    log::get()->warn(
                        "DLAA: scene camera selection hook failed ({}); running without jitter",
                        select_hook.error());
                }
            } else {
                log::get()->warn("DLAA: scene camera setup hook failed; running without jitter");
            }
        }
        if (addrs.output_scaling && g_proj_hook) {
            auto hook = mem::make_hook<SceneDensity>(*addrs.output_scaling + 10);
            if (hook)
                g_density_hook = std::move(*hook);
        }
        reload();
        log::get()->info("Upscaling: resolve hooks installed{}",
                         g_proj_hook ? " with scene camera jitter (FireUi camera excluded)"
                                     : ", no camera jitter");
        return true;
    }
} // namespace hooks
