#include "hooks/gameplay_update.hpp"

#include <Windows.h>

#include "logger.hpp"

#include "hooks/online_disconnect.hpp"
#include "hooks/pause_music.hpp"
#include "mem/hook.hpp"

namespace hooks::gameplay_update {
    namespace {
        mem::MidHook g_update_hook;
        struct Update {
            static constexpr std::string_view name = "GameplayUpdate";
            void                              operator()(mem::Registers &) const {
                pause_music::update();
                online_disconnect::update(GetTickCount64());
            }
        };
    } // namespace

    auto install(std::uintptr_t address) -> bool {
        if (g_update_hook) {
            return true;
        }
        auto hook = mem::make_hook<Update>(address);
        if (!hook) {
            log::get()->error("GameplayUpdate: {}", hook.error());
            return false;
        }
        g_update_hook = std::move(*hook);
        return true;
    }
} // namespace hooks::gameplay_update
