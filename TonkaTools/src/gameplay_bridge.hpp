#pragma once
#include "gameplay_api.hpp"
#include "logger.hpp"
#include <Windows.h>
#include <safetyhook/mid_hook.hpp>
#include <vector>

namespace gameplay {
    namespace detail {
        inline std::vector<GameplayTick> subscribers;
        inline std::uintptr_t site {};
        inline safetyhook::MidHook hook;
        inline bool sealed {};

        inline void update(safetyhook::Context &) {
            const auto now = GetTickCount64();
            for (auto tick : subscribers) tick(now);
        }
    }

    inline bool subscribe(std::uintptr_t site, GameplayTick tick) {
        if (detail::sealed || !site || !tick) return false;
        if (detail::site && detail::site != site) {
            log::get("loader")->warn("Incompatible gameplay update addresses");
            return false;
        }
        detail::site = site;
        detail::subscribers.push_back(tick);
        return true;
    }

    inline void connect() {
        if (detail::sealed || detail::subscribers.empty()) return;
        detail::sealed = true;
        auto hook = safetyhook::MidHook::create(detail::site, &detail::update);
        if (!hook) {
            log::get("loader")->error("Gameplay update hook failed");
            return;
        }
        detail::hook = std::move(*hook);
        log::get("loader")->info("Gameplay update ready: {} subscribers",detail::subscribers.size());
    }
}
