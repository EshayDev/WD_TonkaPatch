#pragma once

#include <cstdint>

#include <array>

namespace hooks::tower_fast_travel::data {
    // Keep in sync with data/tower_fast_travel.json (checked by the data verifier).
    struct Tower {
        std::uint64_t entity;
        std::uint64_t localization;
        const char   *item;
    };
    inline constexpr std::uint64_t         sentinel      = 2097999999999900100ULL;
    inline constexpr std::uint64_t         locked_marker = 2097999999999900000ULL;
    inline constexpr std::array<Tower, 15> towers {{
        {2097999999999900001ULL, 38315, "Items.3954940366"}, // Pequino Village Tower
        {2097999999999900002ULL, 38320, "Items.839152406"},  // Hill Park Tower
        {2097999999999900003ULL, 41214, "Items.3313730618"}, // Theatre Square Tower
        {2097999999999900004ULL, 41220, "Items.3632706690"}, // Riverside Tower
        {2097999999999900005ULL, 41230, "Items.2504922505"}, // South Side Campus Tower
        {2097999999999900006ULL, 41240, "Items.2379176203"}, // Des Monts Canal Tower
        {2097999999999900007ULL, 41245, "Items.2289231344"}, // Calumet Market Tower
        {2097999999999900008ULL, 41250, "Items.1994637679"}, // Lake Shore Tower
        {2097999999999900009ULL, 41255, "Items.1263383132"}, // Woodpark West Tower
        {2097999999999900010ULL, 41235, "Items.2057676993"}, // The Ridge Tower
        {2097999999999900011ULL, 41260, "Items.2980737819"}, // Rossi-Fremont Tower
        {2097999999999900012ULL, 41265, "Items.3704791925"}, // River East Tower
        {2097999999999900013ULL, 41270, "Items.742001353"},  // Gold Coast Tower
        {2097999999999900014ULL, 41275, "Items.994123402"},  // Franklin Tower
        {2097999999999900015ULL, 41280, "Items.2777795267"}, // Pawnee District Tower
    }};
} // namespace hooks::tower_fast_travel::data
