// Tower destinations/unlock IDs adapted from Living_City by The Silver.
// Uses the native inventory and GPS event paths, without LC's Lua framework.
#include "hooks/tower_fast_travel.hpp"

#include <cstring>

#include <atomic>

#include "logger.hpp"

#include "hooks/gameplay_update.hpp"
#include "hooks/hooks.hpp"
#include "hooks/tower_fast_travel_data.hpp"

namespace hooks::tower_fast_travel {
    namespace {
        using Tag                         = game::TowerFastTravelHook;
        using LocalContext                = const std::uint8_t *(*)();
        using EntityReference             = const std::uint8_t *(*)(std::uint64_t);
        using ItemCount                   = std::uint32_t (*)(std::uint64_t, const char *);
        using MapPointEvent               = void (*)(std::uint64_t, bool);
        using MapMarkerPopup              = void (*)(std::uint64_t, std::uint64_t, std::uint64_t);
        LocalContext      g_local_context = nullptr;
        EntityReference   g_reference     = nullptr;
        ItemCount         g_item_count    = nullptr;
        MapPointEvent     g_map_event     = nullptr;
        MapMarkerPopup    g_popup         = nullptr;
        std::atomic<bool> g_ready {false};
        std::uint64_t     g_next_check     = 0;
        std::uint64_t     g_next_refresh   = 0;
        int               g_reported_count = -1;
        bool              g_capture_down   = false;
        unsigned int      g_missing_checks = 0;

        struct MarkerState {
            const std::uint8_t *entity  = nullptr;
            bool                visible = false;
        };
        std::array<MarkerState, data::towers.size() + 1> g_markers {};

        template<typename T>
        auto read(const std::uint8_t *address) -> T {
            T result;
            std::memcpy(&result, address, sizeof(result));
            return result;
        }

        auto entity(std::uint64_t id) -> const std::uint8_t * {
            // Same unretained reference-slot lookup used by the Lua bindings.
            // The entity is read synchronously on the gameplay thread only.
            const auto *reference = g_reference(id);
            return reference ? read<const std::uint8_t *>(reference + 8) : nullptr;
        }

        void set_marker(
            std::size_t index, std::uint64_t id, std::uint64_t label, bool visible, bool refresh) {
            const auto *object = entity(id);
            auto       &state  = g_markers[index];
            if (!object) {
                state = {};
                return;
            }
            if (refresh || state.entity != object || state.visible != visible) {
                if (visible) {
                    // Localization IDs are 64-bit values, not pointers/strings.
                    // The no-mission overload leaves campaign mission ownership alone.
                    g_popup(id, label, 133878); // CTOS TOWER
                }
                g_map_event(id, visible);
                state = {object, visible};
            }
        }
    } // namespace

    void capture_position() {
        const int  key  = registry().config<Tag>().capture_key.get();
        const bool down = key != 0 && (GetAsyncKeyState(key) & 0x8000) != 0;
        const bool pressed = down && !g_capture_down;
        g_capture_down     = down;
        if (!pressed) {
            return;
        }
        const auto *context = g_local_context();
        const auto  player  = context ? read<std::uint64_t>(context + 0x28) : UINT64_MAX;
        const auto *pawn    = player != UINT64_MAX ? entity(player) : nullptr;
        if (!pawn) {
            log::get()->warn("TowerFastTravel: capture ignored, no local player");
            return;
        }
        // Same entity+0x50 world position read by the GetEntityPosition binding.
        log::get()->info("TowerFastTravel: capture {:.3f} {:.3f} {:.3f}",
                         read<float>(pawn + 0x50),
                         read<float>(pawn + 0x54),
                         read<float>(pawn + 0x58));
    }

    void update(std::uint64_t now) {
        if (!g_ready.load(std::memory_order_acquire)) {
            return;
        }
        capture_position();
        if (now < g_next_check) {
            return;
        }
        g_next_check        = now + 1000;
        const auto *context = g_local_context();
        if (!context) {
            g_markers        = {};
            g_next_refresh   = 0;
            g_reported_count = -1;
            return;
        }
        const auto  player = read<std::uint64_t>(context + 0x28);
        const auto *pawn   = player != UINT64_MAX ? entity(player) : nullptr;
        if (!pawn) {
            g_markers        = {};
            g_next_refresh   = 0;
            g_reported_count = -1;
            return;
        }
        const auto *sentinel      = entity(data::sentinel);
        const auto *sentinel_name = sentinel ? read<const char *>(sentinel + 0xE0) : nullptr;
        if (!sentinel_name || std::strcmp(sentinel_name, "TonkaPatch.TowerFastTravel.v1") != 0) {
            if (++g_missing_checks == 10) {
                log::get()->warn(
                    "TowerFastTravel: companion data not loaded; no map changes applied");
            }
            g_markers      = {};
            g_next_refresh = 0;
            return;
        }
        g_missing_checks   = 0;
        const auto *name   = read<const char *>(pawn + 0xE0);
        const bool  active = registry().enabled<Tag>() && name &&
                             std::strcmp(name, "player.MainCharacter.PawnPlayer.dlc01_TBone") != 0;
        // Reapply occasionally for same-address pool reuse after reload/travel.
        const bool refresh = now >= g_next_refresh;
        if (refresh) {
            g_next_refresh = now + 10000;
        }
        int  unlocked = 0;
        bool rossi    = false;
        for (std::size_t i = 0; i < data::towers.size(); ++i) {
            const auto &tower   = data::towers[i];
            const bool  visible = active && g_item_count(player, tower.item) != 0;
            unlocked += visible ? 1 : 0;
            if (i == 10) {
                rossi = visible;
            }
            set_marker(i, tower.entity, tower.localization, visible, refresh);
        }
        // Wards hub unlocked, but Rossi's tower still awaits JURY RIGGED.
        const bool locked = active && !rossi && g_item_count(player, "Items.4176525297") != 0;
        set_marker(data::towers.size(), data::locked_marker, 197450, locked, refresh);
        if (unlocked != g_reported_count) {
            log::get()->info("TowerFastTravel: {}/15 unlocked destinations{}",
                             unlocked,
                             active ? "" : " (disabled or Bad Blood)");
            g_reported_count = unlocked;
        }
    }
} // namespace hooks::tower_fast_travel

namespace hooks {
    auto HookTraits<game::TowerFastTravelHook>::install(const Addrs &addrs) -> bool {
        using namespace tower_fast_travel;
        const auto call = *addrs.local_player_context_call;
        if (*reinterpret_cast<const std::uint8_t *>(call) != 0xE8) {
            return false;
        }
        std::int32_t displacement;
        std::memcpy(&displacement, reinterpret_cast<const void *>(call + 1), sizeof(displacement));
        g_local_context =
            reinterpret_cast<LocalContext>(call + 5 + static_cast<std::intptr_t>(displacement));
        g_reference  = reinterpret_cast<EntityReference>(*addrs.entity_reference);
        g_item_count = reinterpret_cast<ItemCount>(*addrs.inventory_item_count);
        g_map_event  = reinterpret_cast<MapPointEvent>(*addrs.map_point_event);
        g_popup      = reinterpret_cast<MapMarkerPopup>(*addrs.map_marker_popup);
        if (!gameplay_update::install(*addrs.gameplay_update)) {
            return false;
        }
        g_ready.store(true, std::memory_order_release);
        log::get()->info("TowerFastTravel: waiting for local player and companion tower data");
        return true;
    }
} // namespace hooks
