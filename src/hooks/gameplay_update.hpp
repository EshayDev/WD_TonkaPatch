#pragma once

#include <cstdint>

namespace game { struct Addresses; }

namespace hooks::gameplay_update {
    void core_ready(const game::Addresses &addresses);
    // Shared game-thread callback for the hotkey and progression updates.
    auto install(std::uintptr_t address) -> bool;
} // namespace hooks::gameplay_update
