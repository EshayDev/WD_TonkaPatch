// Runs the production updater against simulated native entity/inventory APIs.
#include <cstdio>

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "../../src/hooks/tower_fast_travel.cpp"

namespace hooks {
    auto registry() -> Registry<AllHooks> & {
        static Registry<AllHooks> instance;
        return instance;
    }
    namespace gameplay_update {
        auto install(std::uintptr_t) -> bool {
            return true;
        }
    } // namespace gameplay_update
} // namespace hooks

auto log::get(std::string_view) -> std::shared_ptr<spdlog::logger> {
    static auto logger = [] {
        auto result = std::make_shared<spdlog::logger>("test");
        result->set_level(spdlog::level::off);
        return result;
    }();
    return logger;
}

#define CHECK(x)                                             \
    do {                                                     \
        if (!(x)) {                                          \
            std::printf("FAIL line %d: %s\n", __LINE__, #x); \
            return 1;                                        \
        }                                                    \
    } while (0)

namespace {
    using Bytes = std::array<std::uint8_t, 256>;
    std::array<std::uint8_t, 64>           context {};
    std::map<std::uint64_t, Bytes>         objects;
    std::map<std::uint64_t, Bytes>         slots;
    std::map<std::string, std::uint32_t>   inventory;
    std::map<std::uint64_t, bool>          shown;
    std::map<std::uint64_t, std::uint64_t> labels;
    bool                                   player_loaded = true;
    unsigned int                           events        = 0;

    template<typename T>
    void write(std::uint8_t *destination, T value) {
        std::memcpy(destination, &value, sizeof(value));
    }
    auto local_context() -> const std::uint8_t * {
        return player_loaded ? context.data() : nullptr;
    }
    auto reference(std::uint64_t id) -> const std::uint8_t * {
        const auto          found  = objects.find(id);
        const std::uint8_t *object = found != objects.end() ? found->second.data() : nullptr;
        write(slots[id].data() + 8, object);
        return slots[id].data();
    }
    auto item_count(std::uint64_t player, const char *item) -> std::uint32_t {
        if (player != 42) {
            std::abort();
        }
        const auto found = inventory.find(item);
        return found != inventory.end() ? found->second : 0;
    }
    void event(std::uint64_t id, bool visible) {
        ++events;
        shown[id] = visible;
    }
    void popup(std::uint64_t id, std::uint64_t title, std::uint64_t type) {
        if (type != 133878) {
            std::abort();
        }
        labels[id] = title;
    }
} // namespace

int main() {
    using namespace hooks::tower_fast_travel;
    using Tag = game::TowerFastTravelHook;
    write(context.data() + 0x28, std::uint64_t {42});
    write(objects[42].data() + 0xE0, "player.MainCharacter.PawnPlayer.Aiden2");
    g_local_context = local_context;
    g_reference     = reference;
    g_item_count    = item_count;
    g_map_event     = event;
    g_popup         = popup;
    g_ready.store(true);
    hooks::registry().set_enabled<Tag>(true);

    update(1000);
    CHECK(events == 0); // ASI without companion data must be inert.
    write(objects[data::sentinel].data() + 0xE0, "TonkaPatch.TowerFastTravel.v1");
    for (const auto &tower : data::towers) {
        objects[tower.entity] = {};
    }
    objects[data::locked_marker] = {};
    update(2000);
    CHECK(events == 16);
    CHECK(std::ranges::none_of(shown, [](const auto &entry) { return entry.second; }));
    inventory[data::towers[0].item] = 1;
    inventory["Items.4176525297"]   = 1;
    auto before                     = inventory;
    update(3000);
    CHECK(inventory == before);
    CHECK(shown[data::towers[0].entity]);
    CHECK(shown[data::locked_marker]);
    CHECK(!shown[data::towers[10].entity]);
    CHECK(labels[data::towers[0].entity] == 38315);
    const auto count = events;
    update(3500);
    CHECK(events == count); // Frame calls are throttled.

    inventory[data::towers[10].item] = 1;
    update(4000);
    CHECK(shown[data::towers[10].entity]);
    CHECK(!shown[data::locked_marker]);
    hooks::registry().set_enabled<Tag>(false);
    update(5000);
    CHECK(std::ranges::none_of(shown, [](const auto &entry) { return entry.second; }));
    hooks::registry().set_enabled<Tag>(true);
    update(6000);
    CHECK(shown[data::towers[0].entity] && shown[data::towers[10].entity]);

    write(objects[42].data() + 0xE0, "player.MainCharacter.PawnPlayer.dlc01_TBone");
    update(7000);
    CHECK(std::ranges::none_of(shown, [](const auto &entry) { return entry.second; }));
    write(objects[42].data() + 0xE0, "player.MainCharacter.PawnPlayer.Aiden2");
    update(8000);
    CHECK(shown[data::towers[0].entity]);

    player_loaded = false;
    update(9000);
    inventory.clear(); // Load a different, earlier save.
    shown.clear();
    player_loaded = true;
    update(10000);
    CHECK(shown.size() == 16);
    CHECK(std::ranges::none_of(shown, [](const auto &entry) { return entry.second; }));
    for (const auto &tower : data::towers) {
        inventory[tower.item] = 1;
    }
    update(11000);
    CHECK(std::ranges::count_if(shown, [](const auto &entry) { return entry.second; }) == 15);
    // Same-address world-object reuse must recover, even without a null-player tick.
    shown.clear();
    update(20000);
    CHECK(std::ranges::count_if(shown, [](const auto &entry) { return entry.second; }) == 15);
    // A mismatched companion version must never be treated as our world data.
    write(objects[data::sentinel].data() + 0xE0, "different data version");
    const auto final_count = events;
    update(21000);
    CHECK(events == final_count);
    std::puts(
        "PASS production updater: missing data, locked towers, live unlocks, Rossi gating, no inventory writes, throttle, live toggles, Bad Blood, earlier-save reload, all 15 towers, pooled-object reuse and mismatched data");
}
