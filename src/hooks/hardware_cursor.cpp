#include "hooks/hardware_cursor.hpp"

#include <cstdint>
#include <cstring>

#include <atomic>
#include <chrono>

#include <Windows.h>

#include <Unknwn.h>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp"

#include "hooks/cursor_image.hpp"
#include "hooks/hooks.hpp"
#include "win32/pe.hpp"
#include "mem/inline_hook.hpp"

namespace hooks {
    namespace {
        using Tag = game::HardwareCursorHook;

        // ---- Fire UI side -------------------------------------------------
        //
        // CFireUiManagerImpl keeps the cursor clip's wrapper at +108h (created
        // once +100h is set); the wrapper's +10h is the value handle the Fire
        // UI setters take. The manager update calls set_visible every frame
        // with "a cursor is wanted and the last input was mouse/keyboard".
        constexpr std::size_t kClipCreated = 0x100;
        constexpr std::size_t kClipWrapper = 0x108;
        constexpr std::size_t kClipHandle  = 0x10;

        using SetVisible  = void (*)(void *manager, std::uint8_t show);
        using GetPosition = void (*)(void *manager, float *x, float *y);
        using IsValid     = bool (*)(void *handle);

        safetyhook::InlineHook g_visible_hook;
        GetPosition            g_get_position = nullptr;
        IsValid                g_is_valid     = nullptr;

        // ---- Window side --------------------------------------------------
        constexpr UINT kApplyCursor = WM_APP + 0x54C; // "apply the cursor state"

        std::atomic<HWND>                  g_window {nullptr};
        WNDPROC                            g_previous_proc = nullptr;
        bool                               g_unicode       = true;
        std::atomic<bool>                  g_want {false};    // the menu cursor is up
        bool                               g_shown   = false; // last state handled (UI thread)
        bool                               g_clipped = false;
        bool                               g_restore_input = false; // focus lost, not yet restored
        std::atomic<bool>                  g_mouse_shared {false};  // exclusive mode was refused
        HCURSOR                            g_arrow   = nullptr;
        HCURSOR                            g_custom_cursor = nullptr;
        int                                g_cursor_size   = 0;
        std::optional<cursor_image::Image> g_cursor_image;

        void update_cursor_image() {
            if (!g_cursor_image) {
                return;
            }
            RECT client {};
            if (!GetClientRect(g_window.load(std::memory_order_relaxed), &client) ||
                client.bottom <= 0) {
                return;
            }
            // The bitmap is 32 stage units high on the 1280 x 720 Fire UI stage.
            const int size = std::clamp(MulDiv(client.bottom, 32, 720), 16, 256);
            if (size == g_cursor_size) {
                return;
            }
            g_cursor_size     = size;
            const auto cursor = cursor_image::create(*g_cursor_image, size);
            if (cursor == nullptr) {
                log::get()->warn("HardwareCursor: could not create the {}px game cursor ({})",
                                 size,
                                 GetLastError());
                return;
            }
            const auto previous = g_custom_cursor;
            g_custom_cursor     = cursor;
            g_arrow             = cursor;
            if (GetCursor() == previous) {
                SetCursor(cursor);
            }
            if (previous != nullptr) {
                DestroyCursor(previous);
            }
        }

        // Bounded so a counter the game pushed far negative cannot hang us.
        void set_display_count(bool visible) {
            for (int i = 0; i < 64; ++i) {
                const int count = ShowCursor(visible ? TRUE : FALSE);
                if (visible ? count >= 0 : count < 0) {
                    // Do not keep raising/lowering an already-correct count on
                    // every WM_SETCURSOR. One opposite call restores its value
                    // without changing visibility.
                    if (visible ? count > 0 : count < -1) {
                        ShowCursor(visible ? FALSE : TRUE);
                    }
                    return;
                }
            }
        }

        // On the window's thread: ShowCursor counts are per thread.
        void apply_cursor() {
            update_cursor_image();
            const bool want = g_want.load(std::memory_order_relaxed);
            set_display_count(want);
            SetCursor(want ? g_arrow : nullptr);
        }

        auto CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
            -> LRESULT {
            if (message == kApplyCursor) {
                apply_cursor();
                return 0;
            }
            if (message == WM_SETCURSOR && LOWORD(lparam) == HTCLIENT &&
                registry().enabled<Tag>()) {
                apply_cursor();
                return TRUE;
            }
            // The game's button-down handler reacquires its DirectInput devices and
            // throws away queued keyboard events, so keys held during a click get
            // stuck. An exclusive mouse never sends it these messages; ours does.
            // Pass on only the click that restores input after losing focus.
            if (message == WM_KILLFOCUS) {
                g_restore_input = true;
            } else if (message == WM_ACTIVATE && wparam == WA_ACTIVE) {
                g_restore_input = false; // the game restores input itself here
            } else if (message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN ||
                       message == WM_MBUTTONDOWN) {
                if (g_mouse_shared.load(std::memory_order_relaxed) && !g_restore_input) {
                    return 0;
                }
                g_restore_input = false;
            }
            const WNDPROC previous = g_previous_proc;
            if (message == WM_NCDESTROY) {
                if (g_unicode) {
                    SetWindowLongPtrW(window, GWLP_WNDPROC,
                                      reinterpret_cast<LONG_PTR>(previous));
                } else {
                    SetWindowLongPtrA(window, GWLP_WNDPROC,
                                      reinterpret_cast<LONG_PTR>(previous));
                }
                g_window.store(nullptr);
            }
            const LRESULT result = g_unicode
                                       ? CallWindowProcW(previous, window, message, wparam, lparam)
                                       : CallWindowProcA(previous, window, message, wparam, lparam);
            // The game's button-down handler explicitly calls ShowCursor(FALSE).
            // Restore the menu cursor after it runs: WM_SETCURSOR is not sent
            // while the mouse is captured, so waiting for it loses the arrow
            // until the button is released. Preserve the game's input handling.
            if ((message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN ||
                 message == WM_MBUTTONDOWN) &&
                g_want.load(std::memory_order_relaxed) && registry().enabled<Tag>() &&
                GetForegroundWindow() == window) {
                apply_cursor();
            }
            if (message == WM_SIZE && g_want.load(std::memory_order_relaxed)) {
                update_cursor_image();
            }
            return result;
        }

        struct WindowSearch {
            DWORD pid;
            HWND  best = nullptr;
            LONG  area = 0;
        };

        auto CALLBACK consider_window(HWND window, LPARAM param) -> BOOL {
            auto &find = *reinterpret_cast<WindowSearch *>(param);
            DWORD pid  = 0;
            GetWindowThreadProcessId(window, &pid);
            if (pid != find.pid || !IsWindowVisible(window) ||
                GetWindow(window, GW_OWNER) != nullptr) {
                return TRUE;
            }
            if ((GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) {
                return TRUE;
            }
            wchar_t name[64] {};
            GetClassNameW(window, name, 64);
            if (std::wcscmp(name, L"TonkaPatchProxyPresent") == 0) {
                return TRUE;
            }
            RECT rect {};
            GetClientRect(window, &rect);
            const LONG area = (rect.right - rect.left) * (rect.bottom - rect.top);
            if (area > find.area) {
                find.best = window;
                find.area = area;
            }
            return TRUE;
        }

        // The game's window, subclassed on first use.
        auto game_window() -> HWND {
            HWND window = g_window.load(std::memory_order_relaxed);
            if (window != nullptr && IsWindow(window)) {
                return window;
            }
            WindowSearch find {.pid = GetCurrentProcessId()};
            EnumWindows(&consider_window, reinterpret_cast<LPARAM>(&find));
            if (find.best == nullptr) {
                return nullptr;
            }
            g_unicode = IsWindowUnicode(find.best) != FALSE;
            const LONG_PTR proc = reinterpret_cast<LONG_PTR>(&window_proc);
            g_previous_proc     = reinterpret_cast<WNDPROC>(
                g_unicode ? SetWindowLongPtrW(find.best, GWLP_WNDPROC, proc)
                              : SetWindowLongPtrA(find.best, GWLP_WNDPROC, proc));
            if (g_previous_proc == nullptr) {
                log::get()->error("HardwareCursor: could not subclass the game window ({})",
                                  GetLastError());
                return nullptr;
            }
            wchar_t name[64] {};
            GetClassNameW(find.best, name, 64);
            char narrow[64] {};
            WideCharToMultiByte(CP_UTF8, 0, name, -1, narrow, sizeof(narrow), nullptr, nullptr);
            log::get()->info("HardwareCursor: game window {} (class \"{}\")",
                             static_cast<void *>(find.best), narrow);
            g_window.store(find.best);
            return find.best;
        }

        // ---- Coordinates ---------------------------------------------------

        void client_rect_on_screen(HWND window, RECT &rect) {
            GetClientRect(window, &rect);
            POINT top_left {rect.left, rect.top};
            POINT bottom_right {rect.right, rect.bottom};
            ClientToScreen(window, &top_left);
            ClientToScreen(window, &bottom_right);
            rect = {top_left.x, top_left.y, bottom_right.x, bottom_right.y};
        }

        void keep_cursor_inside(HWND window, bool foreground) {
            // DirectInput no longer holds the mouse exclusively, so keep the
            // cursor from wandering onto other monitors during play; free it
            // in menus and whenever the game is not in front.
            const bool want_clip = foreground && !g_want.load(std::memory_order_relaxed);
            if (want_clip) {
                RECT rect {};
                client_rect_on_screen(window, rect);
                RECT current {};
                GetClipCursor(&current);
                if (!g_clipped || std::memcmp(&rect, &current, sizeof(rect)) != 0) {
                    ClipCursor(&rect);
                    g_clipped = true;
                }
            } else if (g_clipped) {
                ClipCursor(nullptr);
                g_clipped = false;
            }
        }

        auto clip_handle(void *manager) -> void * {
            const auto base = reinterpret_cast<std::uintptr_t>(manager);
            if (*reinterpret_cast<std::uint8_t *>(base + kClipCreated) == 0) {
                return nullptr;
            }
            const auto wrapper = *reinterpret_cast<std::uintptr_t *>(base + kClipWrapper);
            if (wrapper == 0) {
                return nullptr;
            }
            void *handle = *reinterpret_cast<void **>(wrapper + kClipHandle);
            return handle != nullptr && g_is_valid(handle) ? handle : nullptr;
        }

        // The UI stage the Fire UI runtime hit-tests in (its mouse events carry
        // integer stage coordinates, clamped to 0..1279 x 0..719).
        constexpr double kStageWidth  = 1280.0;
        constexpr double kStageHeight = 720.0;

        // The Windows cursor in stage units, or false outside the client area
        // size the UI thread last saw.
        auto cursor_on_stage(HWND window, int &x, int &y) -> bool {
            RECT client {};
            if (!GetClientRect(window, &client) || client.right <= 0 || client.bottom <= 0) {
                return false;
            }
            POINT cursor {};
            GetCursorPos(&cursor);
            ScreenToClient(window, &cursor);
            const double sx = cursor.x * kStageWidth / client.right;
            const double sy = cursor.y * kStageHeight / client.bottom;
            x = static_cast<int>(sx < 0.0 ? 0.0 : sx > kStageWidth - 1.0 ? kStageWidth - 1.0 : sx);
            y = static_cast<int>(sy < 0.0 ? 0.0 : sy > kStageHeight - 1.0 ? kStageHeight - 1.0 : sy);
            return true;
        }

        // Fire UI input dispatch (sub_7FFBFFDB6880): event type at +38h
        // (8 move, 10h button down, 20h button up), x and y at +48h/+4Ch.
        using DispatchEvent = std::uint8_t (*)(void *input, std::uint8_t *event);
        safetyhook::InlineHook g_dispatch_hook;
        std::atomic<std::uint32_t> g_events_logged {0};

        auto detour_dispatch(void *input, std::uint8_t *event) -> std::uint8_t {
            const auto type = *reinterpret_cast<std::uint32_t *>(event + 0x38);
            HWND       window = g_window.load(std::memory_order_relaxed);
            if ((type == 0x08 || type == 0x10 || type == 0x20) && window != nullptr &&
                g_want.load(std::memory_order_relaxed) && registry().enabled<Tag>()) {
                auto *xy = reinterpret_cast<std::int32_t *>(event + 0x48);
                int   x = 0;
                int   y = 0;
                if (cursor_on_stage(window, x, y)) {
                    if (g_events_logged.fetch_add(1, std::memory_order_relaxed) < 40) {
                        log::get()->info("HardwareCursor: event {:#x} at ({}, {}) -> ({}, {})",
                                         type, xy[0], xy[1], x, y);
                    }
                    xy[0] = x;
                    xy[1] = y;
                }
            }
            return g_dispatch_hook.call<std::uint8_t>(input, event);
        }

        void place_os_cursor(void *manager, HWND window) {
            if (clip_handle(manager) == nullptr) {
                return;
            }
            // Start the arrow where the game had its cursor.
            float clip_x = 0.0f;
            float clip_y = 0.0f;
            g_get_position(manager, &clip_x, &clip_y);
            RECT client {};
            GetClientRect(window, &client);
            POINT at {static_cast<LONG>(clip_x * client.right / kStageWidth),
                      static_cast<LONG>(clip_y * client.bottom / kStageHeight)};
            ClientToScreen(window, &at);
            SetCursorPos(at.x, at.y);
        }

        void detour_set_visible(void *manager, std::uint8_t show) {
            if (!registry().enabled<Tag>()) {
                g_visible_hook.call(manager, show);
                return;
            }
            // The clip stays hidden; the Windows cursor stands in for it.
            g_visible_hook.call(manager, static_cast<std::uint8_t>(0));

            HWND window = game_window();
            if (window == nullptr) {
                return;
            }
            const bool foreground = GetForegroundWindow() == window;
            const bool want       = show != 0 && foreground;
            const bool opened     = want && !g_shown;
            if (want != g_shown) {
                g_shown = want;
                g_want.store(want, std::memory_order_relaxed);
                PostMessageW(window, kApplyCursor, 0, 0);
                log::get()->info("HardwareCursor: menu cursor {}", want ? "shown" : "hidden");
            }
            keep_cursor_inside(window, foreground);
            if (opened) {
                place_os_cursor(manager, window);
            }
        }

        // ---- DirectInput --------------------------------------------------
        //
        // An exclusive DirectInput mouse hides the Windows cursor and stops it
        // moving. Ask for a non-exclusive one instead: the game still reads
        // the same relative motion.
        constexpr DWORD kExclusive     = 0x01; // DISCL_EXCLUSIVE
        constexpr DWORD kNonExclusive  = 0x02; // DISCL_NONEXCLUSIVE
        constexpr DWORD kMouseDevType  = 0x12; // DI8DEVTYPE_MOUSE
        constexpr int   kGetCaps       = 3;    // IDirectInputDevice8::GetCapabilities
        constexpr int   kSetCoopLevel  = 13;   // IDirectInputDevice8::SetCooperativeLevel
        constexpr int   kCreateDevice  = 3;    // IDirectInput8::CreateDevice

        struct DevCaps {
            DWORD size, flags, dev_type, axes, buttons, povs, ff_sample_period,
                ff_min_time_resolution, firmware_revision, hardware_revision, ff_driver_version;
        };

        using SetCoopLevel = HRESULT(STDMETHODCALLTYPE *)(void *device, HWND window, DWORD flags);
        using GetCaps      = HRESULT(STDMETHODCALLTYPE *)(void *device, DevCaps *caps);

        safetyhook::InlineHook g_coop_hooks[2];

        auto vslot(void *object, int index) -> void * {
            return (*reinterpret_cast<void ***>(object))[index];
        }

        auto is_mouse(void *device) -> bool {
            DevCaps caps {};
            caps.size = sizeof(caps);
            const auto get_caps = reinterpret_cast<GetCaps>(vslot(device, kGetCaps));
            return SUCCEEDED(get_caps(device, &caps)) && (caps.dev_type & 0xFF) == kMouseDevType;
        }

        template<int Which>
        auto STDMETHODCALLTYPE detour_coop_level(void *device, HWND window, DWORD flags)
            -> HRESULT {
            DWORD wanted = flags;
            if ((flags & kExclusive) != 0 && is_mouse(device)) {
                wanted = (flags & ~kExclusive) | kNonExclusive;
                g_mouse_shared.store(true, std::memory_order_relaxed);
            }
            const HRESULT result =
                g_coop_hooks[Which].call<HRESULT>(device, window, wanted);
            log::get()->info("HardwareCursor: mouse cooperative level 0x{:X} -> 0x{:X} ({:#x})",
                             flags, wanted, static_cast<std::uint32_t>(result));
            return result;
        }

        void hook_direct_input() {
            HMODULE dinput = LoadLibraryW(L"dinput8.dll");
            if (dinput == nullptr) {
                log::get()->warn("HardwareCursor: dinput8.dll not found");
                return;
            }
            using Create = HRESULT(WINAPI *)(HINSTANCE, DWORD, REFIID, void **, IUnknown *);
            const auto create =
                reinterpret_cast<Create>(GetProcAddress(dinput, "DirectInput8Create"));
            if (create == nullptr) {
                return;
            }
            // IID_IDirectInput8A / W and GUID_SysMouse.
            static constexpr GUID iids[2] = {
                {0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}},
                {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}},
            };
            static constexpr GUID sys_mouse = {
                0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
            void *const detours[2] = {reinterpret_cast<void *>(&detour_coop_level<0>),
                                      reinterpret_cast<void *>(&detour_coop_level<1>)};
            void       *hooked[2]  = {};
            for (int i = 0; i < 2; ++i) {
                void *di = nullptr;
                if (FAILED(create(GetModuleHandleW(nullptr), 0x0800, iids[i], &di, nullptr)) ||
                    di == nullptr) {
                    continue;
                }
                using CreateDevice =
                    HRESULT(STDMETHODCALLTYPE *)(void *, REFGUID, void **, IUnknown *);
                void *device = nullptr;
                const auto create_device =
                    reinterpret_cast<CreateDevice>(vslot(di, kCreateDevice));
                if (SUCCEEDED(create_device(di, sys_mouse, &device, nullptr)) &&
                    device != nullptr) {
                    void *target = vslot(device, kSetCoopLevel);
                    if (target != hooked[0]) {
                        if (mem::arm_inline(g_coop_hooks[i], target, detours[i])) {
                            hooked[i] = target;
                        } else {
                            log::get()->warn("HardwareCursor: could not hook the mouse cooperative level");
                        }
                    }
                    static_cast<IUnknown *>(device)->Release();
                }
                static_cast<IUnknown *>(di)->Release();
            }
            log::get()->info("HardwareCursor: DirectInput mouse kept non-exclusive ({} hook(s))",
                             (g_coop_hooks[0] ? 1 : 0) + (g_coop_hooks[1] ? 1 : 0));
        }

        auto rip_call_target(std::uintptr_t call) -> std::uintptr_t {
            std::int32_t disp {};
            std::memcpy(&disp, reinterpret_cast<const void *>(call + 1), sizeof(disp));
            return call + 5 + static_cast<std::intptr_t>(disp);
        }
    } // namespace

    auto HookTraits<Tag>::install(const Addrs &addrs) -> bool {
        const std::uintptr_t set_visible = *addrs.ui_cursor_set_visible;
        // The clip validity check is the call at +29h.
        g_is_valid     = reinterpret_cast<IsValid>(rip_call_target(set_visible + 0x29));
        g_get_position = reinterpret_cast<GetPosition>(*addrs.ui_cursor_get_position);
        g_arrow        = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW
        g_cursor_image = cursor_image::load(
            win32::get_module_path(nullptr).parent_path().parent_path() / L"data_win64");
        if (g_cursor_image) {
            log::get()->info("HardwareCursor: loaded the original cursor from common.dat");
        } else {
            log::get()->warn("HardwareCursor: original texture unavailable; using Windows arrow");
        }

        if (!mem::arm_inline(g_visible_hook,
                             reinterpret_cast<void *>(set_visible),
                             reinterpret_cast<void *>(&detour_set_visible))) {
            log::get()->error("HardwareCursor: failed to hook the UI cursor");
            return false;
        }
        if (!mem::arm_inline(g_dispatch_hook,
                             reinterpret_cast<void *>(*addrs.ui_mouse_event),
                             reinterpret_cast<void *>(&detour_dispatch))) {
            log::get()->error("HardwareCursor: failed to hook the UI mouse events");
            g_visible_hook = {};
            return false;
        }
        hook_direct_input();
        log::get()->info("HardwareCursor: menu cursor drawn by Windows");
        return true;
    }
} // namespace hooks
