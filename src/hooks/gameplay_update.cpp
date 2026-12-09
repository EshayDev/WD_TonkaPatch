#include "hooks/gameplay_update.hpp"

#include <atomic>
#include <mutex>
#include <Windows.h>

#include "logger.hpp"

#include "addon/gameplay_api.hpp"
#include "game/addresses.hpp"
#include "hooks/online_disconnect.hpp"
#include "hooks/online_rewards.hpp"
#include "hooks/pause_music.hpp"
#include "hooks/ulc_weapons.hpp"
#include "mem/hook.hpp"

namespace hooks::gameplay_update {
    namespace {
        mem::MidHook g_update_hook;
        std::atomic<GameplayTick> g_tower_tick {};
        std::mutex g_registration_lock;
        TowerInit g_init {};
        GameplayTick g_tick {};
        TowerAddresses g_towers {};
        std::uintptr_t g_site {};
        bool g_core_ready = false;

        // Either worker can finish first. Only connect after core hooks are installed.
        void connect_towers() {
            if (!g_core_ready || !g_init) {
                return;
            }
            if (g_site && g_init(g_towers) && install(g_site)) {
                g_tower_tick.store(g_tick, std::memory_order_release);
            } else {
                log::get()->warn("TowerFastTravel: could not connect the game update");
            }
        }

        struct Update {
            static constexpr std::string_view name = "GameplayUpdate";
            void                              operator()(mem::Registers &) const {
                pause_music::update();
                const auto now = GetTickCount64();
                online_disconnect::update(now);
                ulc_weapons::update(now);
                online_rewards::update(now);
                if (auto tick = g_tower_tick.load(std::memory_order_acquire)) {
                    tick(now);
                }
            }
        };
    } // namespace

    auto install(std::uintptr_t address) -> bool {
        if (g_update_hook) {
            return true;
        }
        auto hook = mem::make_hook<Update>(address);
        if (!hook) {
            log::get()->error("GameplayUpdate: {}", hook.error());
            return false;
        }
        g_update_hook = std::move(*hook);
        return true;
    }
    void core_ready(const game::Addresses &a) {
        std::scoped_lock lock(g_registration_lock);
        g_towers = {a.local_player_context_call.value_or(0), a.entity_reference.value_or(0),
                    a.inventory_item_count.value_or(0), a.map_point_event.value_or(0),
                    a.map_marker_popup.value_or(0)};
        g_site = a.gameplay_update.value_or(0);
        g_core_ready = true;
        connect_towers();
    }
} // namespace hooks::gameplay_update

extern "C" __declspec(dllexport) void TonkaPatch_RegisterTowerV1(TowerInit init, GameplayTick tick) {
    using namespace hooks::gameplay_update;
    std::scoped_lock lock(g_registration_lock);
    g_init = init;
    g_tick = tick;
    connect_towers();
}
