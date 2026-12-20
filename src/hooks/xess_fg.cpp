#include "hooks/xess_fg.hpp"

#include <cmath>
#include <cstdint>

#include <algorithm>
#include <atomic>
#include <d3d12.h>
#include <mutex>
#include <shared_mutex>
#include <string>

#include <xell/xell.h>
#include <xell/xell_d3d12.h>
#include <xess_fg/xefg_swapchain.h>
#include <xess_fg/xefg_swapchain_d3d12.h>

#include "logger.hpp"

#include "hooks/streamline_fg.hpp"

namespace xess_fg {
    namespace {
        struct Api {
            decltype(&xellD3D12CreateContext) ll_create  = nullptr;
            decltype(&xellDestroyContext)     ll_destroy = nullptr;
            decltype(&xellSetSleepMode)       ll_mode    = nullptr;
            decltype(&xellSleep)              ll_sleep   = nullptr;
            decltype(&xellAddMarkerData)      ll_marker  = nullptr;
            decltype(&xellSetLoggingCallback) ll_log     = nullptr;

            decltype(&xefgSwapChainD3D12CreateContext)          create      = nullptr;
            decltype(&xefgSwapChainD3D12InitFromSwapChainDesc)  init        = nullptr;
            decltype(&xefgSwapChainD3D12GetSwapChainPtr)        get_chain   = nullptr;
            decltype(&xefgSwapChainD3D12TagFrameResource)       tag         = nullptr;
            decltype(&xefgSwapChainTagFrameConstants)           constants   = nullptr;
            decltype(&xefgSwapChainSetLatencyReduction)         set_latency = nullptr;
            decltype(&xefgSwapChainSetEnabled)                  set_enabled = nullptr;
            decltype(&xefgSwapChainSetPresentId)                set_id      = nullptr;
            decltype(&xefgSwapChainGetLastPresentStatus)        status      = nullptr;
            decltype(&xefgSwapChainSetLoggingCallback)          set_log     = nullptr;
            decltype(&xefgSwapChainDestroy)                     destroy     = nullptr;
        };

        struct State {
            Api                     api;
            xell_context_handle_t   latency  = nullptr;
            xefg_swapchain_handle_t swap     = nullptr;
            bool                    inverted = false;
            bool                    enabled  = false;
            bool                    failed   = false;
            float                   cap      = 0.0F;

            std::uint64_t           presents  = 0; // with generation on
            std::uint64_t           generated = 0;
            xefg_swapchain_result_t reported  = XEFG_SWAPCHAIN_RESULT_SUCCESS;
        };

        // The presenter lives until process teardown. Never release its D3D12
        // objects under the loader lock.
        State &s = *new State;

        // The XeLL context is used on the main, render and presenter threads;
        // exclusive only to create and destroy it.
        std::shared_mutex &g_lifetime = *new std::shared_mutex;
        std::atomic<bool>  g_ready {false};

        std::atomic<std::uint32_t> g_last_id {0};
        std::atomic<std::uint32_t> g_simulating {0}; // main loop's current frame
        std::atomic<std::uint32_t> g_rendering {0};  // handed to the renderer, not presented yet

        auto folder() -> std::wstring {
            HMODULE self = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(&folder),
                                    &self)) {
                return {};
            }
            std::wstring path(32768, L'\0');
            const DWORD  length =
                GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()));
            if (!length || length >= path.size()) {
                return {};
            }
            path.resize(length);
            path.resize(path.find_last_of(L"\\/") + 1);
            return path;
        }

        auto open(const std::wstring &dir, const wchar_t *file, const char *name) -> HMODULE {
            const HMODULE module =
                dir.empty() ? nullptr
                            : LoadLibraryExW((dir + file).c_str(),
                                             nullptr,
                                             LOAD_WITH_ALTERED_SEARCH_PATH);
            if (!module) {
                log::get()->error("XeSS FG: cannot load {} beside the ASI ({})",
                                  name,
                                  GetLastError());
            }
            return module;
        }

        // Once per process: the libraries stay mapped across swap chains.
        auto load() -> bool {
            static const bool loaded = [] {
                const auto    dir = folder();
                const HMODULE ll  = open(dir, L"libxell.dll", "libxell.dll");
                const HMODULE fg = ll ? open(dir, L"libxess_fg.dll", "libxess_fg.dll") : nullptr;
                if (!fg) {
                    return false;
                }
                bool       all     = true;
                const auto resolve = [&]<typename T>(HMODULE module, const char *name, T &fn) {
                    fn = reinterpret_cast<T>(GetProcAddress(module, name));
                    if (!fn) {
                        log::get()->error("XeSS FG: missing export {}", name);
                        all = false;
                    }
                };
                auto &a = s.api;
                resolve(ll, "xellD3D12CreateContext", a.ll_create);
                resolve(ll, "xellDestroyContext", a.ll_destroy);
                resolve(ll, "xellSetSleepMode", a.ll_mode);
                resolve(ll, "xellSleep", a.ll_sleep);
                resolve(ll, "xellAddMarkerData", a.ll_marker);
                resolve(ll, "xellSetLoggingCallback", a.ll_log);
                resolve(fg, "xefgSwapChainD3D12CreateContext", a.create);
                resolve(fg, "xefgSwapChainD3D12InitFromSwapChainDesc", a.init);
                resolve(fg, "xefgSwapChainD3D12GetSwapChainPtr", a.get_chain);
                resolve(fg, "xefgSwapChainD3D12TagFrameResource", a.tag);
                resolve(fg, "xefgSwapChainTagFrameConstants", a.constants);
                resolve(fg, "xefgSwapChainSetLatencyReduction", a.set_latency);
                resolve(fg, "xefgSwapChainSetEnabled", a.set_enabled);
                resolve(fg, "xefgSwapChainSetPresentId", a.set_id);
                resolve(fg, "xefgSwapChainGetLastPresentStatus", a.status);
                resolve(fg, "xefgSwapChainSetLoggingCallback", a.set_log);
                resolve(fg, "xefgSwapChainDestroy", a.destroy);
                return all;
            }();
            return loaded;
        }

        void log_message(const char *library, const char *message, bool error) {
            if (error) {
                log::get()->error("{}: {}", library, message ? message : "");
            } else {
                log::get()->warn("{}: {}", library, message ? message : "");
            }
        }

        // Negative results are errors, positive ones warnings.
        auto ok(int result, const char *operation) -> bool {
            if (result < 0) {
                log::get()->error("XeSS FG: {} failed ({})", operation, result);
            } else if (result > 0) {
                log::get()->warn("XeSS FG: {} returned warning {}", operation, result);
            }
            return result >= 0;
        }

        // A failure while presenting turns generation off until the next resize.
        auto runtime_ok(int result, const char *operation) -> bool {
            if (result >= 0) {
                return true;
            }
            if (!s.failed) {
                ok(result, operation);
            }
            s.failed = true;
            return false;
        }

        auto set_sleep_mode(std::uint32_t interval_us) -> bool {
            xell_sleep_params_t params {};
            params.bLowLatencyMode   = 1;
            params.minimumIntervalUs = interval_us;
            return ok(s.api.ll_mode(s.latency, &params), "XeLL sleep mode");
        }

        void marker(std::uint32_t id, xell_latency_marker_type_t type) {
            if (id != 0) {
                s.api.ll_marker(s.latency, id, type);
            }
        }

        void enable(bool on) {
            if (on == s.enabled) {
                return;
            }
            if (runtime_ok(s.api.set_enabled(s.swap, on ? 1U : 0U), on ? "enable" : "disable")) {
                s.enabled = on;
                log::get()->info("XeSS FG: generation {}", on ? "on" : "off");
            }
        }

        // Splits the view-projection as streamline_fg does: rows 0, 1 and 3 are
        // scaled camera axes, row 2 is A * row 3 + (0, 0, 0, B). XeSS takes
        // row-vector matrices in row-major order, the transpose of ours.
        auto make_constants(const streamline_fg::Camera          &camera,
                            xefg_swapchain_frame_constant_data_t &out) -> bool {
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
            const double a = dot(8, 12) / w;
            for (int i = 0; i < 4; ++i) {
                out.viewMatrix[i * 4]     = static_cast<float>(m[i] / x);
                out.viewMatrix[i * 4 + 1] = static_cast<float>(m[4 + i] / y);
                out.viewMatrix[i * 4 + 2] = m[12 + i];
            }
            out.viewMatrix[15]       = 1.0F;
            out.projectionMatrix[0]  = static_cast<float>(x);
            out.projectionMatrix[5]  = static_cast<float>(y);
            out.projectionMatrix[10] = static_cast<float>(a);
            out.projectionMatrix[11] = 1.0F;
            out.projectionMatrix[14] = static_cast<float>(m[11] - a * m[15]);
            out.jitterOffsetX        = std::clamp(camera.jitter_x, -0.5F, 0.5F);
            out.jitterOffsetY        = std::clamp(camera.jitter_y, -0.5F, 0.5F);
            out.motionVectorScaleX   = 1.0F; // Already in render pixels.
            out.motionVectorScaleY   = 1.0F;
            out.resetHistory         = camera.reset ? 1U : 0U;
            return true;
        }

        auto tag(std::uint32_t                  id,
                 xefg_swapchain_resource_type_t type,
                 ID3D12Resource                *resource,
                 std::uint32_t                  width,
                 std::uint32_t                  height) -> bool {
            xefg_swapchain_d3d12_resource_data_t data {};
            data.type     = type;
            data.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
            // Shared textures allow simultaneous access: always in COMMON.
            data.incomingState = D3D12_RESOURCE_STATE_COMMON;
            data.resourceSize  = {width, height};
            data.pResource     = resource;
            return runtime_ok(s.api.tag(s.swap, nullptr, id, &data), "tag resource");
        }

        auto submit(std::uint32_t id, const streamline_fg::Inputs &in) -> bool {
            xefg_swapchain_frame_constant_data_t constants {};
            if (!make_constants(in.camera, constants) ||
                !tag(id, XEFG_SWAPCHAIN_RES_DEPTH, in.depth, in.width, in.height) ||
                !tag(id, XEFG_SWAPCHAIN_RES_MOTION_VECTOR, in.motion, in.width, in.height)) {
                return false;
            }
            // Helps the model tell the HUD apart. The HUD is still
            // interpolated: composing it would hold it to the base frame rate.
            if (in.hudless && !tag(id,
                                   XEFG_SWAPCHAIN_RES_HUDLESS_COLOR,
                                   in.hudless,
                                   in.output_width,
                                   in.output_height)) {
                return false;
            }
            return runtime_ok(s.api.constants(s.swap, id, &constants), "frame constants");
        }
    } // namespace

    auto create(ID3D12Device                *device,
                IDXGIFactory4               *factory,
                ID3D12CommandQueue          *queue,
                HWND                         window,
                const DXGI_SWAP_CHAIN_DESC1 &desc,
                bool                         depth_inverted,
                IDXGISwapChain3            **out) -> bool {
        if (!out || !device || !factory || !queue || !window || s.swap || s.latency || !load()) {
            return false;
        }
        *out = nullptr;
        const std::unique_lock lock(g_lifetime);

        const auto start = [&] {
            // Frame generation refuses to start without an enabled XeLL context.
            if (!ok(s.api.ll_create(device, &s.latency), "create XeLL") || !s.latency) {
                return false;
            }
            s.api.ll_log(s.latency,
                         XELL_LOGGING_LEVEL_WARNING,
                         [](const char *message, xell_logging_level_t level) {
                             log_message("XeLL", message, level == XELL_LOGGING_LEVEL_ERROR);
                         });
            if (!set_sleep_mode(0) || !ok(s.api.create(device, &s.swap), "create context") ||
                !s.swap) {
                return false;
            }
            s.api.set_log(
                s.swap,
                XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING,
                [](const char *message, xefg_swapchain_logging_level_t level, void *) {
                    log_message("XeSS FG", message, level == XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR);
                },
                nullptr);
            xefg_swapchain_d3d12_init_params_t params {};
            params.initFlags = depth_inverted ? XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH
                                              : XEFG_SWAPCHAIN_INIT_FLAG_NONE;
            params.maxInterpolatedFrames = 1;
            params.uiMode                = XEFG_SWAPCHAIN_UI_MODE_AUTO;
            return ok(s.api.set_latency(s.swap, s.latency), "connect XeLL") &&
                   ok(s.api.init(s.swap, window, &desc, nullptr, queue, factory, &params),
                      "create swapchain") &&
                   ok(s.api.get_chain(s.swap, IID_PPV_ARGS(out)), "get swapchain") && *out;
        };
        if (!start()) {
            return false; // The caller's shutdown() cleans up.
        }
        s.inverted = depth_inverted;
        g_ready.store(true);
        log::get()->info("XeSS FG: created DX12 swapchain with XeLL, {} depth",
                         depth_inverted ? "inverted" : "normal");
        return true;
    }

    auto active() -> bool {
        return g_ready.load(std::memory_order_acquire);
    }

    void before_kick() {
        if (!active()) {
            return;
        }
        const std::shared_lock lock(g_lifetime);
        const std::uint32_t    id = g_simulating.exchange(0);
        if (active() && id != 0) {
            marker(id, XELL_SIMULATION_END);
            marker(id, XELL_RENDERSUBMIT_START);
            g_rendering.store(id);
        }
    }

    void after_kick() {
        if (!active()) {
            return;
        }
        const std::shared_lock lock(g_lifetime);
        if (!active()) {
            return;
        }
        std::uint32_t id = ++g_last_id;
        if (id == 0) { // 0 means no frame
            id = ++g_last_id;
        }
        const auto            result = s.api.ll_sleep(s.latency, id);
        static std::once_flag first_sleep;
        std::call_once(first_sleep, [result] {
            log::get()->info("XeSS FG: first XeLL sleep result {}", static_cast<int>(result));
        });
        marker(id, XELL_SIMULATION_START);
        g_simulating.store(id);
    }

    auto take_frame() -> std::uint32_t {
        if (!active()) {
            return 0;
        }
        const std::shared_lock lock(g_lifetime);
        const std::uint32_t    id = g_rendering.exchange(0);
        if (active()) {
            marker(id, XELL_RENDERSUBMIT_END);
        }
        return id;
    }

    void set_output_cap(float fps) {
        if (!active() || fps == s.cap) {
            return;
        }
        s.cap = fps;
        set_sleep_mode(fps > 1.0F ? static_cast<std::uint32_t>(std::lround(1e6F / fps)) : 0U);
    }

    auto output_cap() -> float {
        return s.cap;
    }

    void prepare(std::uint32_t id, const streamline_fg::Inputs *in, bool generate) {
        if (!active()) {
            return;
        }
        if (in && in->camera.depth_inverted != s.inverted && !s.failed) {
            log::get()->error("XeSS FG: depth direction differs from [Upscaling] DepthInverted, "
                              "disabling generation");
            s.failed = true;
        }
        const bool wanted = generate && !s.failed && id != 0 && in && in->depth && in->motion &&
                            in->width && in->height;
        enable(wanted);
        if (wanted && !submit(id, *in)) {
            enable(false);
        }
        if (id != 0) {
            runtime_ok(s.api.set_id(s.swap, id), "present id");
        }
    }

    void present_start(std::uint32_t id) {
        if (active()) {
            marker(id, XELL_PRESENT_START);
        }
    }

    void present_end(std::uint32_t id) {
        if (!active()) {
            return;
        }
        marker(id, XELL_PRESENT_END);
        xefg_swapchain_present_status_t status {};
        if (!s.enabled || s.api.status(s.swap, &status) < 0) {
            return;
        }
        ++s.presents;
        s.generated += status.framesPresented > 1 ? status.framesPresented - 1 : 0;
        // Warnings are expected while history builds up after a reset.
        if (status.frameGenResult < 0 && status.frameGenResult != s.reported) {
            s.reported = status.frameGenResult;
            log::get()->error("XeSS FG: interpolation failed ({})",
                              static_cast<int>(status.frameGenResult));
        }
        if (s.presents == 10 || s.presents % 600 == 0) {
            log::get()->info("XeSS FG: {} frames presented, {} generated", s.presents, s.generated);
        }
    }

    void pause() {
        if (active()) {
            enable(false);
            s.failed = false;
        }
    }

    void shutdown() {
        g_ready.store(false);
        const std::unique_lock lock(g_lifetime); // waits for a sleep in progress
        if (s.swap && !ok(s.api.destroy(s.swap), "destroy swapchain")) {
            // Still referenced and still using XeLL: leave both alive. create()
            // then refuses to make another.
            return;
        }
        s.swap = nullptr;
        if (s.latency) {
            ok(s.api.ll_destroy(s.latency), "destroy XeLL");
        }
        const Api api = s.api;
        s             = {};
        s.api         = api;
        g_simulating.store(0);
        g_rendering.store(0);
    }
} // namespace xess_fg
