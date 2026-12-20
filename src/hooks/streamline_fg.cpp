#include "hooks/streamline_fg.hpp"

#include <cstdint>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <d3d12.h>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>

#include <Windows.h>
#include <wrl/client.h>

#include <sl.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

#include "logger.hpp" // IWYU pragma: keep

namespace streamline_fg {
    namespace {
        // A custom engine names itself with a project id of its own; NGX
        // refuses to start without one. Keep it fixed.
        constexpr const char *kProjectId = "3f6a0c2e-9d14-4b7a-8e25-6c1d0b9f4a73";

        constexpr std::array kFeatures {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};

        struct Api {
            PFun_slInit                *init                 = nullptr;
            PFun_slFreeResources       *free_resources       = nullptr;
            PFun_slIsFeatureSupported  *is_feature_supported = nullptr;
            PFun_slGetFeatureFunction  *get_feature_function = nullptr;
            PFun_slGetNewFrameToken    *get_new_frame_token  = nullptr;
            PFun_slSetConstants        *set_constants        = nullptr;
            PFun_slSetTagForFrame      *set_tag_for_frame    = nullptr;
            PFun_slSetD3DDevice        *set_d3d_device       = nullptr;
            PFun_slUpgradeInterface    *upgrade_interface    = nullptr;
        };

        struct State {
            HMODULE         module   = nullptr;
            Api             api;
            bool            started  = false;
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            std::shared_mutex callbacks;
            bool            reflex_only = false;
            bool            retained = false;
            std::atomic<bool> attached {false};
            std::atomic<bool> reflex_enabled {false};
            bool            on       = false; // DLSSGMode::eOn set
            bool            had_inputs = false; // last frame, for history resets
            bool            reported = false;
            std::uint32_t   max_generated = 0;
            std::wstring    dir;
        };

        auto state() -> State & {
            static State s;
            return s;
        }

        const sl::ViewportHandle kViewport {0U};

        void log_from_streamline(sl::LogType type, const char *message) {
            std::string_view text {message != nullptr ? message : ""};
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
                text.remove_suffix(1);
            }
            switch (type) {
                case sl::LogType::eError:
                    log::get()->error("Streamline: {}", text);
                    break;
                case sl::LogType::eWarn:
                    log::get()->warn("Streamline: {}", text);
                    break;
                default:
                    log::get()->debug("Streamline: {}", text);
                    break;
            }
        }

        template<typename T>
        auto resolve(HMODULE m, const char *name, T *&fn) -> bool {
            fn = reinterpret_cast<T *>(GetProcAddress(m, name)); // NOLINT
            if (fn == nullptr) {
                log::get()->error("Streamline: sl.interposer.dll has no {}", name);
            }
            return fn != nullptr;
        }

        // The "streamline" folder next to the ASI.
        auto folder() -> std::wstring {
            HMODULE self = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&folder), // NOLINT
                               &self);
            std::wstring path(MAX_PATH, L'\0');
            path.resize(GetModuleFileNameW(self, path.data(), MAX_PATH));
            path.resize(path.find_last_of(L"\\/") + 1);
            return path + L"streamline";
        }

        auto narrow(const std::wstring &w) -> std::string {
            std::string s(w.size() * 3 + 1, '\0');
            s.resize(static_cast<std::size_t>(WideCharToMultiByte(CP_UTF8,
                                                                  0,
                                                                  w.c_str(),
                                                                  static_cast<int>(w.size()),
                                                                  s.data(),
                                                                  static_cast<int>(s.size()),
                                                                  nullptr,
                                                                  nullptr)));
            return s;
        }

        // Frame tokens by frame id: made on the game's main thread, used on
        // the thread presenting the frame and on ours.
        struct Tokens {
            std::mutex                                          mutex;
            std::array<std::pair<std::uint32_t, sl::FrameToken *>, 32> ring {};
            std::uint32_t                                       last = 0;
        };

        auto tokens() -> Tokens & {
            static Tokens t;
            return t;
        }

        std::atomic<std::uint32_t> g_simulating {0}; // main loop's current frame
        std::atomic<std::uint32_t> g_rendering {0};  // handed to the renderer, not presented yet

        std::atomic<bool> g_generating {false};

        auto new_frame() -> std::uint32_t {
            auto                  &t = tokens();
            const std::scoped_lock lock(t.mutex);
            const std::uint32_t    id    = ++t.last;
            sl::FrameToken        *token = nullptr;
            if (state().api.get_new_frame_token(token, &id) != sl::Result::eOk) {
                token = nullptr;
            }
            t.ring.at(id % t.ring.size()) = {id, token};
            return id;
        }

        auto token_of(std::uint32_t id) -> sl::FrameToken * {
            auto                  &t = tokens();
            const std::scoped_lock lock(t.mutex);
            const auto            &e = t.ring.at(id % t.ring.size());
            return e.first == id && id != 0 ? e.second : nullptr;
        }

        void marker(sl::PCLMarker m, std::uint32_t id) {
            if (auto *token = token_of(id); token != nullptr) {
                slPCLSetMarker(m, *token);
            }
        }

        void set_mode(State &s, bool on) {
            if (on == s.on) {
                return;
            }
            sl::DLSSGOptions options {};
            options.mode                = on ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
            options.numFramesToGenerate = 1;
            // Off across resizes and loading: keep the memory so it comes back
            // without a stutter.
            options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
            if (const sl::Result r = slDLSSGSetOptions(kViewport, options); r != sl::Result::eOk) {
                log::get()->error("Streamline: slDLSSGSetOptions failed ({})", static_cast<int>(r));
                return;
            }
            s.on = on;
            s.retained |= on;
            g_generating.store(on);
            log::get()->info("Streamline: DLSS Frame Generation {}", on ? "on" : "off");
        }

        using Mat4 = std::array<double, 16>;

        auto invert(const Mat4 &m, Mat4 &out) -> bool {
            Mat4 a = m;
            Mat4 r {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            for (std::size_t c = 0; c < 4; ++c) {
                std::size_t p = c;
                for (std::size_t i = c + 1; i < 4; ++i) {
                    if (std::abs(a.at(i * 4 + c)) > std::abs(a.at(p * 4 + c))) {
                        p = i;
                    }
                }
                const double v = a.at(p * 4 + c);
                if (!(std::abs(v) > 1e-30)) {
                    return false;
                }
                for (std::size_t k = 0; k < 4; ++k) {
                    std::swap(a.at(p * 4 + k), a.at(c * 4 + k));
                    std::swap(r.at(p * 4 + k), r.at(c * 4 + k));
                }
                for (std::size_t k = 0; k < 4; ++k) {
                    a.at(c * 4 + k) /= v;
                    r.at(c * 4 + k) /= v;
                }
                for (std::size_t i = 0; i < 4; ++i) {
                    const double f = a.at(i * 4 + c);
                    if (i == c || f == 0.0) {
                        continue;
                    }
                    for (std::size_t k = 0; k < 4; ++k) {
                        a.at(i * 4 + k) -= f * a.at(c * 4 + k);
                        r.at(i * 4 + k) -= f * r.at(c * 4 + k);
                    }
                }
            }
            out = r;
            return true;
        }

        // Streamline takes row-vector matrices: the transpose of ours.
        auto to_sl(const Mat4 &m) -> sl::float4x4 {
            sl::float4x4 r;
            for (std::uint32_t row = 0; row < 4; ++row) {
                r.setRow(row,
                         {static_cast<float>(m.at(row)),
                          static_cast<float>(m.at(4 + row)),
                          static_cast<float>(m.at(8 + row)),
                          static_cast<float>(m.at(12 + row))});
            }
            return r;
        }

        // Splits a view-projection into what Streamline wants to know. Rows of
        // a clip = M * v matrix: 0 = right * P00, 1 = up * P11, 3 = forward
        // (w = view depth), 2 = A * row 3 + (0, 0, 0, B).
        auto make_constants(const Inputs &in, sl::Constants &c) -> bool {
            const auto  &m   = in.camera.view_proj;
            const auto   row = [&](std::size_t r, std::size_t i) {
                return static_cast<double>(m.at(r * 4 + i));
            };
            const auto dot3 = [&](std::size_t a, std::size_t b) {
                return row(a, 0) * row(b, 0) + row(a, 1) * row(b, 1) + row(a, 2) * row(b, 2);
            };
            const double p00 = std::sqrt(dot3(0, 0));
            const double p11 = std::sqrt(dot3(1, 1));
            const double fl2 = dot3(3, 3);
            if (!(p00 > 1e-6) || !(p11 > 1e-6) || !(std::abs(fl2 - 1.0) < 0.01)) {
                return false;
            }
            const double a = dot3(2, 3) / fl2;
            const double b = row(2, 3) - a * row(3, 3);
            double       n = std::abs(a) > 1e-12 ? -b / a : 0.0;
            double       f = std::abs(1.0 - a) > 1e-12 ? b / (1.0 - a) : 1e6;
            if (n > f) {
                std::swap(n, f);
            }
            if (!(n > 0.0) || !(f > n) || !std::isfinite(f)) {
                n = 0.1;
                f = 1e5;
            }
            const double da = -row(0, 3) / p00;
            const double db = -row(1, 3) / p11;
            const double dc = -row(3, 3);
            const auto   pos = [&](std::size_t i) {
                return static_cast<float>(row(0, i) / p00 * da + row(1, i) / p11 * db +
                                          row(3, i) * dc);
            };

            const Mat4 proj {p00, 0, 0, 0, 0, p11, 0, 0, 0, 0, a, b, 0, 0, 1, 0};
            Mat4       proj_inv {};
            Mat4       reproj_inv {};
            if (!invert(proj, proj_inv) || !invert(in.camera.reproj, reproj_inv)) {
                return false;
            }
            const Mat4 unit {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            c.cameraViewToClip    = to_sl(proj);
            c.clipToCameraView    = to_sl(proj_inv);
            c.clipToLensClip      = to_sl(unit);
            c.clipToPrevClip      = to_sl(in.camera.reproj);
            c.prevClipToClip      = to_sl(reproj_inv);
            c.jitterOffset        = {in.camera.jitter_x, in.camera.jitter_y};
            c.mvecScale           = {1.0F / static_cast<float>(in.width),
                                     1.0F / static_cast<float>(in.height)};
            c.cameraPinholeOffset = {0.0F, 0.0F};
            c.cameraPos           = {pos(0), pos(1), pos(2)};
            c.cameraRight         = {static_cast<float>(row(0, 0) / p00),
                                     static_cast<float>(row(0, 1) / p00),
                                     static_cast<float>(row(0, 2) / p00)};
            c.cameraUp            = {static_cast<float>(row(1, 0) / p11),
                                     static_cast<float>(row(1, 1) / p11),
                                     static_cast<float>(row(1, 2) / p11)};
            c.cameraFwd           = {m[12], m[13], m[14]};
            c.cameraNear          = static_cast<float>(n);
            c.cameraFar           = static_cast<float>(f);
            c.cameraFOV           = static_cast<float>(2.0 * std::atan(1.0 / p11));
            c.cameraAspectRatio   = static_cast<float>(p11 / p00);
            const auto flag       = [](bool v) { return v ? sl::Boolean::eTrue : sl::Boolean::eFalse; };
            c.depthInverted         = flag(in.camera.depth_inverted);
            c.cameraMotionIncluded  = sl::Boolean::eTrue;
            c.motionVectors3D       = sl::Boolean::eFalse;
            c.motionVectorsJittered = sl::Boolean::eFalse;
            c.reset                 = flag(in.camera.reset);

            static bool logged = false;
            if (!logged) {
                logged = true;
                log::get()->info(
                    "Streamline: first camera: near {:.3f}, far {:.0f}, vertical FOV {:.1f} deg, aspect {:.3f}, position {:.1f} {:.1f} {:.1f}",
                    n,
                    f,
                    c.cameraFOV * 57.29578F,
                    c.cameraAspectRatio,
                    c.cameraPos.x,
                    c.cameraPos.y,
                    c.cameraPos.z);
            }
            return true;
        }

        auto set_inputs(State &s, sl::FrameToken &token, const Inputs &in) -> bool {
            sl::Constants c {};
            if (!make_constants(in, c)) {
                return false;
            }
            if (!s.had_inputs) {
                c.reset = sl::Boolean::eTrue;
            }
            if (const sl::Result r = s.api.set_constants(c, token, kViewport);
                r != sl::Result::eOk) {
                log::get()->error("Streamline: slSetConstants failed ({})", static_cast<int>(r));
                return false;
            }
            // Shared textures allow simultaneous access: always in COMMON.
            constexpr auto kState = static_cast<std::uint32_t>(D3D12_RESOURCE_STATE_COMMON);
            sl::Resource depth {sl::ResourceType::eTex2d, in.depth, nullptr, nullptr, kState};
            sl::Resource motion {sl::ResourceType::eTex2d, in.motion, nullptr, nullptr, kState};
            sl::Resource hudless {sl::ResourceType::eTex2d, in.hudless, nullptr, nullptr, kState};
            const sl::Extent extent {0, 0, in.width, in.height};
            const sl::Extent output {0, 0, in.output_width, in.output_height};
            constexpr auto   kLife = sl::ResourceLifecycle::eValidUntilPresent;
            const std::array tags {
                sl::ResourceTag {&depth, sl::kBufferTypeDepth, kLife, &extent},
                sl::ResourceTag {&motion, sl::kBufferTypeMotionVectors, kLife, &extent},
                sl::ResourceTag {in.hudless != nullptr ? &hudless : nullptr,
                                 sl::kBufferTypeHUDLessColor,
                                 kLife,
                                 &output},
            };
            if (const sl::Result r = s.api.set_tag_for_frame(
                    token, kViewport, tags.data(), static_cast<uint32_t>(tags.size()), nullptr);
                r != sl::Result::eOk) {
                log::get()->error("Streamline: slSetTagForFrame failed ({})", static_cast<int>(r));
                return false;
            }
            return true;
        }

    } // namespace

    auto start(bool reflex_only) -> bool {
        auto &s = state();
        if (s.attached) {
            return s.reflex_only == reflex_only;
        }
        s.reflex_only = reflex_only;
        if (s.started) {
            return true;
        }
        // Header helpers cache plugin function pointers. Keep one SL session
        // even if FSR goes first. Only DLSS-G gets an upgraded factory.
        s.dir                   = folder();
        const std::wstring path = s.dir + L"\\sl.interposer.dll";
        if (!s.module) {
            s.module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        }
        if (s.module == nullptr) {
            log::get()->error("Streamline: could not load {} ({})",
                              narrow(path),
                              GetLastError());
            return false;
        }
        Api &a = s.api;
        if (!resolve(s.module, "slInit", a.init) ||
            !resolve(s.module, "slFreeResources", a.free_resources) ||
            !resolve(s.module, "slIsFeatureSupported", a.is_feature_supported) ||
            !resolve(s.module, "slGetFeatureFunction", a.get_feature_function) ||
            !resolve(s.module, "slGetNewFrameToken", a.get_new_frame_token) ||
            !resolve(s.module, "slSetConstants", a.set_constants) ||
            !resolve(s.module, "slSetTagForFrame", a.set_tag_for_frame) ||
            !resolve(s.module, "slSetD3DDevice", a.set_d3d_device) ||
            !resolve(s.module, "slUpgradeInterface", a.upgrade_interface)) {
            return false;
        }

        static const wchar_t *paths[1];
        paths[0] = s.dir.c_str();
        sl::Preferences pref {};
        pref.showConsole        = false;
        pref.logLevel           = sl::LogLevel::eDefault;
        pref.logMessageCallback = log_from_streamline;
        pref.pathsToPlugins     = paths;
        pref.numPathsToPlugins  = 1;
        pref.featuresToLoad     = kFeatures.data();
        pref.numFeaturesToLoad  = static_cast<uint32_t>(kFeatures.size());
        // Only the plugins in our folder: no downloaded ones.
        pref.flags = sl::PreferenceFlags::eDisableCLStateTracking |
                     sl::PreferenceFlags::eUseManualHooking |
                     sl::PreferenceFlags::eUseFrameBasedResourceTagging;
        pref.engine        = sl::EngineType::eCustom;
        pref.engineVersion = "Disrupt";
        pref.projectId     = kProjectId;
        pref.renderAPI     = sl::RenderAPI::eD3D12;
        if (const sl::Result r = a.init(pref, sl::kSDKVersion); r != sl::Result::eOk) {
            log::get()->error("Streamline: slInit failed ({})",
                              static_cast<int>(r));
            return false;
        }
        s.started = true;
        log::get()->info("Streamline: started from {}", narrow(s.dir));
        return true;
    }

    auto attach(ID3D12Device *device) -> bool {
        auto &s = state();
        if (!s.started || !device) {
            return false;
        }
        // D3D12CreateDevice returns the same device per adapter. Keep it alive
        // between proxy lifetimes rather than rebinding live SL plugins.
        if (!s.device) {
            if (const sl::Result r = s.api.set_d3d_device(device); r != sl::Result::eOk) {
                log::get()->error("Streamline: slSetD3DDevice failed ({})", static_cast<int>(r));
                return false;
            }
            s.device = device;
        } else if (s.device.Get() != device) {
            log::get()->error("Streamline: cannot switch D3D12 devices within a session");
            return false;
        }
        LUID            luid = device->GetAdapterLuid();
        sl::AdapterInfo adapter {};
        adapter.deviceLUID            = reinterpret_cast<uint8_t *>(&luid); // NOLINT
        adapter.deviceLUIDSizeInBytes = sizeof(luid);
        for (const sl::Feature f : std::span(kFeatures).subspan(s.reflex_only ? 1 : 0)) {
            if (const sl::Result r = s.api.is_feature_supported(f, adapter);
                r != sl::Result::eOk) {
                log::get()->warn("Streamline: feature {} not supported ({})",
                                 static_cast<std::uint32_t>(f),
                                 static_cast<int>(r));
                return false;
            }
        }
        sl::ReflexOptions reflex {};
        reflex.mode = sl::ReflexMode::eLowLatency;
        if (const sl::Result r = slReflexSetOptions(reflex); r != sl::Result::eOk) {
            log::get()->error("Streamline: slReflexSetOptions failed ({})",
                              static_cast<int>(r));
            return false;
        }
        s.reflex_enabled = true;
        s.attached = true;
        log::get()->info("Streamline: Reflex enabled with {} Frame Generation",
                         s.reflex_only ? "FSR" : "DLSS");
        return true;
    }

    auto upgrade(void **factory) -> bool {
        auto &s = state();
        if (!active() || s.reflex_only) {
            return false;
        }
        if (const sl::Result r = s.api.upgrade_interface(factory); r != sl::Result::eOk) {
            log::get()->error("Streamline: slUpgradeInterface failed ({})", static_cast<int>(r));
            return false;
        }
        return true;
    }

    void detach() {
        auto &s = state();
        if (!s.attached.exchange(false) && !s.reflex_enabled) {
            return;
        }
        // The presenter is drained, but the main thread may still be inside
        // ReflexSleep. Finish its markers before handing latency control to XeLL.
        const std::unique_lock lock(s.callbacks);
        set_mode(s, false);
        if (s.retained && !s.on) {
            const auto r = s.api.free_resources(sl::kFeatureDLSS_G, kViewport);
            if (r != sl::Result::eOk) {
                log::get()->warn("Streamline: slFreeResources failed ({})", static_cast<int>(r));
            }
        }
        sl::ReflexOptions reflex {};
        reflex.mode = sl::ReflexMode::eOff;
        if (const auto r = slReflexSetOptions(reflex); r != sl::Result::eOk) {
            log::get()->error("Streamline: disabling Reflex failed ({})", static_cast<int>(r));
        } else {
            s.reflex_enabled = false;
        }
        s.on            = false;
        s.retained      = false;
        s.had_inputs    = false;
        s.reported      = false;
        s.max_generated = 0;
        g_generating.store(false);
        g_simulating.store(0);
        g_rendering.store(0);
        // Preserve monotonically increasing SL frame IDs across switches.
        tokens().ring = {};
    }

    auto reflex_disabled() -> bool {
        return !state().reflex_enabled.load();
    }

    auto active() -> bool {
        return state().attached.load();
    }

    void before_kick() {
        const std::shared_lock lock(state().callbacks);
        if (!active()) {
            return;
        }
        if (const std::uint32_t id = g_simulating.exchange(0); id != 0) {
            marker(sl::PCLMarker::eSimulationEnd, id);
            marker(sl::PCLMarker::eRenderSubmitStart, id);
            g_rendering.store(id);
        }
    }

    auto after_kick() -> bool {
        const std::shared_lock lock(state().callbacks);
        if (!active()) {
            return false;
        }
        const std::uint32_t id = new_frame();
        if (auto *token = token_of(id); token != nullptr) {
            const auto result = slReflexSleep(*token);
            static std::once_flag first_sleep;
            std::call_once(first_sleep, [result] {
                log::get()->info("Streamline: first Reflex sleep result {}", static_cast<int>(result));
            });
        }
        marker(sl::PCLMarker::eSimulationStart, id);
        g_simulating.store(id);
        return g_generating.load();
    }

    auto take_frame() -> std::uint32_t {
        const std::shared_lock lock(state().callbacks);
        if (!active()) {
            return 0;
        }
        std::uint32_t id = g_rendering.exchange(0);
        if (id == 0) {
            // Presented outside the main loop (loading screens, videos).
            id = new_frame();
            marker(sl::PCLMarker::eSimulationStart, id);
            marker(sl::PCLMarker::eSimulationEnd, id);
            marker(sl::PCLMarker::eRenderSubmitStart, id);
        }
        marker(sl::PCLMarker::eRenderSubmitEnd, id);
        return id;
    }

    void prepare(std::uint32_t id, const Inputs *inputs, bool generate) {
        auto &s = state();
        if (!active() || s.reflex_only) {
            return;
        }
        auto *token  = token_of(id);
        bool  tagged = false;
        if (token != nullptr && inputs != nullptr) {
            tagged = set_inputs(s, *token, *inputs);
        }
        s.had_inputs = tagged;
        set_mode(s, tagged && generate);
    }

    void present_start(std::uint32_t id) {
        if (active()) {
            marker(sl::PCLMarker::ePresentStart, id);
        }
    }

    void present_end(std::uint32_t id) {
        auto &s = state();
        if (!active()) {
            return;
        }
        marker(sl::PCLMarker::ePresentEnd, id);
        if (!s.on) {
            return;
        }
        sl::DLSSGState st {};
        if (slDLSSGGetState(kViewport, st, nullptr) != sl::Result::eOk) {
            return;
        }
        if (s.max_generated == 0) {
            s.max_generated = st.numFramesToGenerateMax;
            log::get()->info("Streamline: DLSS-G can generate up to {} frames, minimum size {}",
                             st.numFramesToGenerateMax,
                             st.minWidthOrHeight);
        }
        if (st.status != sl::DLSSGStatus::eOk && !s.reported) {
            s.reported = true;
            log::get()->warn("Streamline: DLSS-G status 0x{:X}",
                             static_cast<std::uint32_t>(st.status));
        }
    }

    void pause() {
        auto &s = state();
        if (active()) {
            s.had_inputs = false;
            set_mode(s, false);
        }
    }

} // namespace streamline_fg

// The feature helpers in Streamline's headers (slDLSSGSetOptions,
// slReflexSleep, slPCLSetMarker...) call this; nothing links sl.interposer.lib,
// so forward to the loaded DLL.
extern "C" auto slGetFeatureFunction(sl::Feature feature, const char *name, void *&function)
    -> sl::Result {
    const auto &a = streamline_fg::state().api;
    if (a.get_feature_function == nullptr) {
        return sl::Result::eErrorNotInitialized;
    }
    return a.get_feature_function(feature, name, function);
}
