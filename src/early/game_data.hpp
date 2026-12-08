#pragma once

#include <atomic>
#include <Windows.h>
#include "gamedata/edits.hpp"

namespace early {
    struct GameDataState {
        enum Status : std::uint32_t { pending, ready, failed };

        bool                       configured = false; // any data feature enabled
        bool                       armed      = false; // file API hooks in place
        gamedata::Features         features;
        std::atomic<std::uint32_t> status {pending};
        std::atomic<std::uint32_t> opens {0};        // patch1 handles virtualized
        std::atomic<std::uint64_t> served_reads {0}; // reads answered from memory
        std::size_t                resources  = 0;
        bool                       from_cache = false;
        std::uint32_t              build_ms   = 0;
        char                       message[512] {}; // failure reason
    };

    auto game_data_state() -> GameDataState &;
    // Serves the enabled game-data edits through a virtual data_win64\patch1
    // (early/game_data.cpp). Game files are never written.
    void install_game_data(HMODULE module, const gamedata::Features &features);
} // namespace early
