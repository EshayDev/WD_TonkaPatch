#pragma once

#include <utility>

#include <safetyhook/inline_hook.hpp>

namespace mem {
    // Creates the hook disarmed, stores it in `slot`, and only then arms it.
    // A hook created armed is live before `slot` holds it, so a game thread
    // reaching the detour in that window calls an empty trampoline (address 0).
    inline auto arm_inline(safetyhook::InlineHook &slot, void *target, void *detour) -> bool {
        if (target == nullptr) {
            return false;
        }
        auto result =
            safetyhook::InlineHook::create(target, detour, safetyhook::InlineHook::StartDisabled);
        if (!result) {
            return false;
        }
        slot = std::move(*result);
        if (!slot.enable()) {
            slot.reset();
            return false;
        }
        return true;
    }
} // namespace mem
