#include "hooks/job_threads.hpp"

#include "logger.hpp"

#include "early/early.hpp"
#include "hooks/hooks.hpp"
#include "mem/signatures.hpp"

namespace hooks {
    auto HookTraits<game::JobThreadsHook>::install(const Addrs & /*addrs*/) -> bool {
        const auto &st = early::job_threads_state();
        if (!st.armed) {
            log::get()->error("JobThreads: early patch failed ({}), game default kept", st.error);
            auto late = patterns::find_unique("JOB_WORKER_DEFAULT", early::job_worker_pattern, 0x15);
            if (late) {
                log::get()->info("JobThreads: the pattern matches now at 0x{:X} (code not ready "
                                 "at plugin load)",
                                 *late);
            } else {
                log::get()->info("JobThreads: the pattern does not match now either: {}",
                                 late.error());
            }
            return false;
        }
        log::get()->info("JobThreads: engine requests {} job workers (game: 4; capped at "
                         "logical cores - 4)",
                         st.workers);
        return true;
    }
} // namespace hooks
