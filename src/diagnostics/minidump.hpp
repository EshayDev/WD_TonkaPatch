#pragma once

#include <Windows.h>

namespace diagnostics {
    // Off until the plugin's INI says otherwise, so a crash never leaves a .dmp
    // behind unless the user asked for one.
    void set_minidumps_enabled(bool enabled);

    void write_minidump(EXCEPTION_POINTERS *ep);
} // namespace diagnostics
