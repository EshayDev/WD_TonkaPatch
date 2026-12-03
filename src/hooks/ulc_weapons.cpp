// Uses the three access IDs identified by hardVatsuki's ULC Weapons mod.
// https://www.nexusmods.com/watchdogs/mods/574
#include "hooks/ulc_weapons.hpp"

#include <cstring>

#include <atomic>

#include "logger.hpp"

#include "hooks/gameplay_update.hpp"
#include "hooks/hooks.hpp"

namespace hooks::ulc_weapons {
    namespace {
        using Tag                        = game::UlcWeaponsHook;
        using GetLocalPlayer             = const std::uint8_t *(*)();
        using HasAccessId                = bool (*)(std::uint64_t entity, const char *access_id);
        using AddAccessId                = void (*)(std::uint64_t entity, const char *access_id);
        GetLocalPlayer    g_local_player = nullptr;
        HasAccessId       g_has_access   = nullptr;
        AddAccessId       g_add_access   = nullptr;
        std::atomic<bool> g_ready {false};
        std::uint64_t     g_next_check = 0;
        bool              g_reported   = false;

        constexpr std::array<const char *, 3> kWeaponAccessIds {
            "AccessId.711573486",  // Gold D50
            "AccessId.1549867744", // MP-412
            "AccessId.826878181",  // R-33B
        };
    } // namespace

    void update(std::uint64_t now) {
        if (!g_ready.load(std::memory_order_acquire) || !registry().enabled<Tag>() ||
            now < g_next_check) {
            return;
        }
        g_next_check       = now + 1000;
        const auto *player = g_local_player();
        if (player == nullptr) {
            g_reported = false;
            return;
        }
        // Same local-player context and entity identifier used by the game's
        // own GetLocalPlayerEntityId / access-ID Lua bindings. Those bindings
        // resolve and retain the entity, validate its component and database
        // resource, then dispatch the normal unlock/inventory notifications.
        std::uint64_t entity;
        std::memcpy(&entity, player + 0x28, sizeof(entity));
        if (entity == UINT64_MAX) {
            g_reported = false;
            return;
        }
        bool all_unlocked = true;
        for (const auto *id : kWeaponAccessIds) {
            if (!g_has_access(entity, id)) {
                g_reported = false;
                g_add_access(entity, id);
                all_unlocked = g_has_access(entity, id) && all_unlocked;
            }
        }
        if (all_unlocked && !g_reported) {
            log::get()->info("UlcWeapons: Gold D50, MP-412 and R-33B access IDs unlocked");
            g_reported = true;
        }
    }
} // namespace hooks::ulc_weapons

namespace hooks {
    auto HookTraits<game::UlcWeaponsHook>::install(const Addrs &addrs) -> bool {
        using namespace ulc_weapons;
        const auto call = *addrs.local_player_context_call;
        if (*reinterpret_cast<const std::uint8_t *>(call) != 0xE8) {
            return false;
        }
        std::int32_t displacement;
        std::memcpy(&displacement, reinterpret_cast<const void *>(call + 1), sizeof(displacement));
        g_local_player =
            reinterpret_cast<GetLocalPlayer>(call + 5 + static_cast<std::intptr_t>(displacement));
        g_has_access = reinterpret_cast<HasAccessId>(*addrs.has_access_id);
        g_add_access = reinterpret_cast<AddAccessId>(*addrs.add_access_id);
        if (!gameplay_update::install(*addrs.gameplay_update)) {
            return false;
        }
        g_ready.store(true, std::memory_order_release);
        log::get()->info("UlcWeapons: waiting for local-player progression");
        return true;
    }
} // namespace hooks
