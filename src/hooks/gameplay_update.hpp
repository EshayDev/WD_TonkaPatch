#pragma once

#include <cstdint>

namespace hooks::gameplay_update {
    // Shared game-thread callback for online disconnect and pause music.
    auto install(std::uintptr_t address) -> bool;
} // namespace hooks::gameplay_update
