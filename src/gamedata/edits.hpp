#pragma once

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "gamedata/format.hpp"
#include "gamedata/json.hpp"

// The game-data edits, ported from tools/build-data.py and tools/world_tuning.py.
// Each one checks the stock values it changes and throws gamedata::Error when a
// baseline is not stock (another mod, or an installed data build), so nothing
// is ever patched twice.
namespace gamedata {
    struct Features {
        bool towers       = false;
        bool events       = false;
        bool parked_cars  = false;
        bool civilians    = false;
        bool traffic      = false;
        bool system_keys  = false;
        bool ragdoll      = false;
        bool stealth_walk = false;
        bool phone_zoom   = false;
        bool puddle_ripples = false;
        bool takedown_dof   = false;
        bool bedbug_floor   = false;

        [[nodiscard]] auto any() const -> bool {
            return towers || events || parked_cars || civilians || traffic || system_keys ||
                   ragdoll || stealth_walk || phone_zoom || puddle_ripples ||
                   takedown_dof || bedbug_floor;
        }
        [[nodiscard]] auto names() const -> std::vector<std::string>;
    };

    // Reads a resource by archive path from the baseline (patch1, patch,
    // common, the world archive, then videos), or throws.
    using Reader = std::function<Bytes(const std::string &)>;
    // Archive path -> new resource bytes.
    using Replacements = std::map<std::string, Bytes>;

    void build_edits(const Features &features, const json::Value &towers,
                     const json::Value &tuning, const Reader &read, Replacements &out);
} // namespace gamedata
