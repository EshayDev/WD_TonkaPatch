#pragma once

#include <utility>

#include <Windows.h>

#include <safetyhook/inline_hook.hpp>

namespace early::detail {
    // Most kernel32 exports are thin jumps into kernelbase. Hooking the kernelbase
    // body catches callers of either module, so prefer it when it exports the name.
    inline auto resolve_api(const char *name) -> void * {
        for (const auto *module : {L"kernelbase.dll", L"kernel32.dll"}) {
            if (auto *h = GetModuleHandleW(module)) {
                if (auto *fn = GetProcAddress(h, name)) {
                    return reinterpret_cast<void *>(fn);
                }
            }
        }
        return nullptr;
    }

    // Created disarmed and enabled only once stored: an armed hook could be hit
    // by another thread before `slot` holds it, and calling through an empty
    // hook never reaches the real function.
    inline auto arm(safetyhook::InlineHook &slot, const char *name, void *detour) -> bool {
        auto *target = resolve_api(name);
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
} // namespace early::detail
