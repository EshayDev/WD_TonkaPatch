#include "hooks/hooks.hpp"

namespace hooks {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
    auto registry() -> Registry<AllHooks> & {
        static Registry<AllHooks> instance;
        return instance;
    }
#pragma clang diagnostic pop
} // namespace hooks
