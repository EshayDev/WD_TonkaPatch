#pragma once

#include <cstdint>

#include <array>
#include <string_view>

namespace hooks::online_rewards::data {
    // Vanilla patch.fat: itemlists.lib -> items.lib -> accessid.lib. These are
    // reward bundles, NOT the contract result / statistic / notoriety paths.
    struct Reward {
        std::string_view name;
        const char      *list;
        const char      *access;
        bool             achievement;
    };

    // playerprogressionnode.lib keys, in the same order as rewards below.
    // UI state follows actual reward ownership, not fabricated contract stats.
    inline constexpr std::array<std::uint32_t, 11> reward_nodes {
        2644623317U,
        4089298434U,
        489330991U,
        1932957944U,
        1499022367U,
        996599690U,
        3647077051U,
        3963247648U,
        3247168640U,
        1090583162U,
        807961041U,
    };

    inline constexpr auto rewards = std::to_array<Reward>({
        {"SG-90", "ItemLists.3531725122", "AccessId.4247744898", false},
        {"SO Vector .45ACP", "ItemLists.906987135", "AccessId.3868960355", false},
        {"OCP-11", "ItemLists.1376452536", "AccessId.2994718848", false},
        {"MP-9mm", "ItemLists.2036285309", "AccessId.1712357529", false},
        {"Livraga LE", "ItemLists.2013570391", "AccessId.897717192", false},
        {"Chicago Way loadout", "ItemLists.2784259300", "AccessId.3124148398", false},
        {"Firepower loadout", "ItemLists.1023229278", "AccessId.591390996", false},
        {"Heavy Duty loadout", "ItemLists.1274678728", "AccessId.1413011842", false},
        // These three bundles only grant the progression-screen reward flags.
        // Actual platform achievements use PlayerAwardsService separately.
        {"Piggyback reward flag", "ItemLists.2393618967", "AccessId.2414502829", true},
        {"Hackification reward flag", "ItemLists.237018349", "AccessId.258032983", true},
        {"Superhighway reward flag", "ItemLists.2548329197", "AccessId.650120443", true},
    });

    // rewardhudnotification keys shown by the weapon and loadout lists above.
    inline constexpr std::array<std::uint32_t, 7> notifications {
        449514573U,
        497469524U,
        2587896503U,
        2637033134U,
        183691765U,
        3908494304U,
        116949708U, // shared by the last two loadouts
    };

    // playerprogressionsystem_232d1c9e.obj / MultiPlayer / Notoriety /
    // NotorietyPerks. Keep the override restricted to these six descriptors.
    inline constexpr std::array<std::uint32_t, 6> perks {
        2372089765U, // Vehicle Damage Boost
        1754025171U, // Nitro Boost
        3842265520U, // Jam Coms Boost
        2612478913U, // Precision Scanning
        1737090703U, // Contract Bonus
        3344027784U, // Security Footage
    };

    struct Achievement {
        std::uint32_t    index;
        std::string_view name;
    };
    // engine/settings/win64/playerawards.xml: designIndex == platformIndex.
    inline constexpr auto          achievements     = std::to_array<Achievement>({
        {32, "Hackification"},
        {33, "Piggyback"},
        {34, "Superhighway"},
    });
    inline constexpr std::uint32_t achievement_stat = 0x9CE5DEAC; // Stat_AchievementUnlocked
} // namespace hooks::online_rewards::data
