#pragma once

namespace hooks::hbao_jitter {
    // Install before enabling DLAA jitter: WD's HBAO+ SDK rejects off-centre
    // projection matrices. The predicate follows DLAA's active jitter state.
    auto install(bool (*jitter_active)()) -> bool;
} // namespace hooks::hbao_jitter
