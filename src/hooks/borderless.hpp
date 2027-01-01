#pragma once

#include <Windows.h>

namespace hooks::borderless {
    // Only WD's undecorated game window. Never touch a proxy, a decorated
    // window, or a monitor's display mode.
    inline auto eligible(HWND window) -> bool {
        wchar_t name[64] {};
        if (!window || !IsWindowVisible(window) || IsIconic(window) ||
            !GetClassNameW(window, name, 64) || lstrcmpiW(name, L"Watch_Dogs") != 0)
            return false;
        const auto style = GetWindowLongPtrW(window, GWL_STYLE);
        return style && !(style & (WS_CHILD | WS_CAPTION | WS_THICKFRAME)) &&
               !(GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW);
    }

    inline auto bounds(HWND window, RECT &before, RECT &target) -> bool {
        MONITORINFO info {};
        info.cbSize = sizeof(info);
        if (!eligible(window) || !GetWindowRect(window, &before) ||
            !GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &info))
            return false;
        target = info.rcMonitor;
        return target.right > target.left && target.bottom > target.top &&
               !EqualRect(&before, &target);
    }

    inline auto expand(HWND window, const RECT &target) -> bool {
        const auto width = target.right - target.left;
        const auto height = target.bottom - target.top;
        // Like FCP, don't block the render thread on the window thread.
        return SetWindowPos(window, nullptr, target.left, target.top, width, height,
                            SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS) != FALSE;
    }
} // namespace hooks::borderless
