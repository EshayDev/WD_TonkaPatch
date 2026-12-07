#include <algorithm>
#include <cstdint>
#include <cstring>

#include <Windows.h>

#include "early/early.hpp"
#include "game/addresses.hpp"
#include "mem/protect.hpp"
#include "mem/signatures.hpp"

namespace early {
    auto find_job_worker_default() -> std::expected<std::uintptr_t, std::string> {
        if (game::is_asia_106329()) {
            constexpr auto asia_job_worker_pattern =
                "44 88 A3 9C 00 00 00 C7 83 A0 00 00 00 04 00 00 00 48 89 43 10";
            return patterns::find_unique("JOB_WORKER_DEFAULT", asia_job_worker_pattern, 13);
        }
        return patterns::find_unique("JOB_WORKER_DEFAULT", job_worker_pattern, 0x15);
    }

    auto job_threads_state() -> JobThreadsState & {
        static JobThreadsState state;
        return state;
    }

    // Engine startup (sub_7FFBFD4B5000) stores the CJobScheduler2 worker
    // request, config+0xA0 = 4, before -shadercompilerthreads may raise it
    // to 64. The scheduler starts min(request, max(2, cores - 4)) workers
    // during engine init, well before the hook registry installs, so the
    // default's immediate is patched here.
    void install_job_threads(int workers) {
        auto &st      = job_threads_state();
        st.configured = true;
        st.workers    = static_cast<std::uint32_t>(std::clamp(workers, 2, 32));
        auto site     = find_job_worker_default();
        if (!site) {
            strncpy_s(st.error, site.error().c_str(), _TRUNCATE);
            return;
        }
        // VMProtect's hook denies VirtualProtect here; NtProtectVirtualMemory
        // through a real process handle passes (see mem/protect.cpp).
        const auto method = mem::protect_method();
        mem::set_protect_method(mem::ProtectMethod::nt_protect);
        const auto old = mem::detail::protect(*site, 4, PAGE_EXECUTE_READWRITE);
        if (old) {
            std::memcpy(reinterpret_cast<void *>(*site), &st.workers, 4);
            mem::detail::unprotect(*site, 4, *old);
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void *>(*site), 4);
        }
        mem::set_protect_method(method);
        if (!old) {
            strncpy_s(st.error, "NtProtectVirtualMemory failed", _TRUNCATE);
            return;
        }
        st.armed = true;
    }
} // namespace early
