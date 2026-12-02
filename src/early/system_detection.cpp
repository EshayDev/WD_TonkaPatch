#include <cctype>

#include <string_view>

#include <Windows.h>

#include <safetyhook/inline_hook.hpp>

#include "early/api_hook.hpp"
#include "early/early.hpp"

// Disrupt_b64.dll loads Ubisoft's systemdetection64.dll with LoadLibraryA,
// resolves GetHardwareInstance and GetScoreInstance with GetProcAddress and
// keeps the module until shutdown, when it calls FreeLibrary. Answering that
// one LoadLibraryA with this plugin's own handle makes GetProcAddress find this
// plugin's exports of the same names (sysdetect/gear.cpp), so the original DLL
// is never loaded and no game file is replaced.
namespace early {
    namespace {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
#pragma clang diagnostic ignored "-Wglobal-constructors"
        safetyhook::InlineHook g_load_library_a;
#pragma clang diagnostic pop

        auto is_system_detection(const char *path) -> bool {
            if (path == nullptr) {
                return false;
            }
            std::string_view name(path);
            if (const auto slash = name.find_last_of("\\/"); slash != std::string_view::npos) {
                name.remove_prefix(slash + 1);
            }
            const auto iequal = [](std::string_view a, std::string_view b) -> bool {
                if (a.size() != b.size()) {
                    return false;
                }
                for (std::size_t i = 0; i < a.size(); ++i) {
                    if (std::tolower(static_cast<unsigned char>(a[i])) !=
                        std::tolower(static_cast<unsigned char>(b[i]))) {
                        return false;
                    }
                }
                return true;
            };
            return iequal(name, "systemdetection64.dll") || iequal(name, "systemdetection64");
        }

        auto WINAPI load_library_a(LPCSTR name) -> HMODULE {
            if (is_system_detection(name)) {
                // Takes a reference, so the game's FreeLibrary at shutdown is balanced
                // and never unloads this plugin.
                HMODULE self = nullptr;
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                       reinterpret_cast<LPCWSTR>(&load_library_a),
                                       &self)) {
                    system_detection_state().intercepted.fetch_add(1, std::memory_order_relaxed);
                    return self;
                }
            }
            // unsafe_call: never unhooked, and call() would hold a mutex across the
            // loader lock, which can deadlock against a DllMain that loads a library.
            return g_load_library_a.unsafe_call<HMODULE>(name);
        }
    } // namespace

    auto system_detection_state() -> SystemDetectionState & {
        static constinit SystemDetectionState state;
        return state;
    }

    void install_system_detection() {
        auto &st      = system_detection_state();
        st.configured = true;
        st.armed      = detail::arm(g_load_library_a,
                                    "LoadLibraryA",
                                    reinterpret_cast<void *>(&load_library_a));
    }
} // namespace early
