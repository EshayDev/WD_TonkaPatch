#pragma once

#include <cstdint>

#include <filesystem>
#include <string>
#include <string_view>

#include "gamedata/edits.hpp"
#include "gamedata/format.hpp"

// The game reads the edited resources from a virtual patch1: the real
// patch1.fat index with the edited entries pointing past the end of the real
// patch1.dat, where `tail` holds them. Nothing is written to the game folder.
namespace gamedata {
    struct VirtualPatch {
        Bytes         fat;         // the whole virtual patch1.fat
        std::uint64_t dat_real = 0; // real patch1.dat size, served from disk
        std::uint64_t tail_at  = 0; // virtual patch1.dat offset of `tail`
        Bytes         tail;
        std::size_t   resources = 0;
        bool          from_cache = false;

        [[nodiscard]] auto dat_size() const -> std::uint64_t {
            return tail_at + tail.size();
        }
    };

    struct BuildInput {
        std::filesystem::path data_dir; // game data_win64
        std::filesystem::path cache;    // Cache beside the game-data add-on.
        Features              features;
        std::string_view      towers_spec; // data/tower_fast_travel.json
        std::string_view      tuning_spec; // data/world_tuning.json
        std::string_view      version;     // plugin version, part of the cache key
    };

    // Throws gamedata::Error; the game then reads its own files untouched.
    auto build_virtual_patch(const BuildInput &input) -> VirtualPatch;
} // namespace gamedata
