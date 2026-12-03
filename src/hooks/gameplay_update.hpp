#pragma once

#include <cstdint>

namespace hooks::gameplay_update {
    // Shared game-thread callback for the hotkey and progression updates.
    auto install(std::uintptr_t address) -> bool;
} // namespace hooks::gameplay_update
