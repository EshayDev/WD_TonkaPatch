// Runs the production hook against isolated stub services and an executable
// copy of the game's CMP/JB register layout. Never opens or launches the game.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <array>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <Windows.h>

#include "../../src/hooks/online_rewards.cpp"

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
namespace diagnostics {
    auto current_hook_name() -> std::string_view {
        return {};
    }
    void patch_registry::register_patch(
        std::uintptr_t, std::size_t, std::span<const std::uint8_t>, std::string_view, PatchType) {}
    auto callback_fault_filter(EXCEPTION_POINTERS *, std::string_view) -> int {
        std::puts("FAIL: production callback faulted");
        std::abort();
    }
} // namespace diagnostics

#define CHECK(value)                                             \
    do {                                                         \
        if (!(value)) {                                          \
            std::printf("FAIL line %d: %s\n", __LINE__, #value); \
            return 1;                                            \
        }                                                        \
    } while (false)

namespace {
    using Tag         = game::OnlineRewardsHook;
    using Eligibility = bool (*)(const void *, std::uint32_t, std::uint32_t *);
    Eligibility                                 eligibility = nullptr;
    std::array<std::uint8_t, 48>                context {};
    std::array<std::uint8_t, 600>               progression {};
    std::array<std::uint8_t, 64>                session {};
    std::array<std::uint8_t, 80>                service {};
    std::array<std::uint8_t, 26500>             tracking {};
    std::array<std::array<std::uint8_t, 64>, 4> award_objects {};
    std::array<std::uint8_t *, 4>               award_pointers {};
    std::uint8_t                               *progression_slot = progression.data();
    std::uint8_t                               *session_slot     = session.data();
    std::uint8_t                               *service_slot     = service.data();
    std::array<std::uint8_t, 7> progression_load {}, session_load {}, service_load {};
    std::array<std::uint8_t, 5> local_call {};
    bool                        player_ready = false, reward_ready = true, invaded = false;
    bool                        invalid_call = false;
    std::uint64_t               player_id    = 0xFEDCBA9876543210ULL;
    std::uint64_t               now          = 1000;
    unsigned                    refreshes = 0, rewards = 0, awards = 0;
    std::set<std::uint32_t>     active_perks;
    std::map<std::uint64_t, std::set<std::string>> unlocked;
    std::map<std::uint64_t, std::uint64_t>         achievement_samples;
    std::vector<std::uint32_t>                     submitted;
    // Independent expected vanilla bundle -> flag mapping. The Python check
    // also verifies the complete production table against actual game data.
    const std::map<std::string, std::string> bundles {
        {"ItemLists.3531725122", "AccessId.4247744898"},
        {"ItemLists.906987135", "AccessId.3868960355"},
        {"ItemLists.1376452536", "AccessId.2994718848"},
        {"ItemLists.2036285309", "AccessId.1712357529"},
        {"ItemLists.2013570391", "AccessId.897717192"},
        {"ItemLists.2784259300", "AccessId.3124148398"},
        {"ItemLists.1023229278", "AccessId.591390996"},
        {"ItemLists.1274678728", "AccessId.1413011842"},
        {"ItemLists.2393618967", "AccessId.2414502829"},
        {"ItemLists.237018349", "AccessId.258032983"},
        {"ItemLists.2548329197", "AccessId.650120443"},
    };
    constexpr std::array<std::uint32_t, 6> keys {
        2372089765U,
        1754025171U,
        3842265520U,
        2612478913U,
        1737090703U,
        3344027784U,
    };
    constexpr std::array<std::uint32_t, 6> thresholds {500, 2000, 5000, 7500, 10000, 12500};

    template<typename T>
    void put(std::uint8_t *at, T value) {
        std::memcpy(at, &value, sizeof(value));
    }

    auto local_context() -> const std::uint8_t * {
        return player_ready ? context.data() : nullptr;
    }
    auto has_access(std::uint64_t entity, const char *access) -> bool {
        invalid_call |= entity != player_id;
        return unlocked[entity].contains(access);
    }
    auto in_multiplayer(const std::uint8_t *state) -> bool {
        invalid_call |= state != session.data();
        return invaded;
    }
    void execute(std::uint64_t entity, const char *list) {
        invalid_call |= entity != player_id || !bundles.contains(list) || invaded;
        if (reward_ready && bundles.contains(list)) {
            unlocked[entity].insert(bundles.at(list));
            ++rewards;
        }
    }
    auto tracking_stat_stub(std::uint32_t  name,
                            std::uint32_t  value,
                            std::uint64_t *result,
                            std::uint64_t  index) -> bool {
        invalid_call |= name != 0x9CE5DEAC || value != 2 || index < 32 || index > 34;
        const auto found = achievement_samples.find(index);
        if (found == achievement_samples.end()) {
            return false;
        }
        *result = found->second;
        return true;
    }
    void award(std::uint8_t *owner, std::uint8_t *object) {
        const auto index = hooks::online_rewards::read<std::uint32_t>(object + 32);
        invalid_call |= owner != service.data() || index < 32 || index > 34 || invaded;
        achievement_samples[index] = 1;
        submitted.push_back(index);
        ++awards;
    }
    void refresh(std::uint8_t *owner, bool notify, bool persist) {
        invalid_call |= owner != progression_slot || notify || persist;
        ++refreshes;
        active_perks.clear();
        const auto score = hooks::online_rewards::read<std::uint32_t>(owner + 0x170);
        for (std::size_t i = 0; i < keys.size(); ++i) {
            const std::array<std::uint32_t, 4> record {0, 0, thresholds[i], keys[i]};
            std::uint32_t                      observed_score = UINT32_MAX;
            if (eligibility(record.data(), score, &observed_score)) {
                active_perks.insert(keys[i]);
            }
            invalid_call |= observed_score != score;
        }
    }
    void rip_load(std::uint8_t *code, const void *slot) {
        code[0] = 0x48;
        code[1] = 0x8B;
        code[2] = 0x0D;
        const auto delta =
            reinterpret_cast<std::intptr_t>(slot) - reinterpret_cast<std::intptr_t>(code + 7);
        if (delta < INT32_MIN || delta > INT32_MAX) {
            std::abort();
        }
        put(code + 3, static_cast<std::int32_t>(delta));
    }
    void tick() {
        hooks::online_rewards::update(now);
        now += 1000;
    }
} // namespace

auto main() -> int {
    CHECK(!hooks::HookTraits<Tag>::enabled_by_default);
    // push r13/rbx; mov r13d,edx; mov rbx,rcx; cmp r13d,[rbx+8];
    // JB false; mov eax,1; jmp done; false: xor eax,eax;
    // done: mov [r8],r13d; pop rbx/r13; ret.
    const std::uint8_t branch[] {
        0x41, 0x55, 0x53, 0x41, 0x89, 0xD5, 0x48, 0x89, 0xCB, 0x44, 0x3B, 0x6B,
        0x08, 0x0F, 0x82, 0x07, 0,    0,    0,    0xB8, 1,    0,    0,    0,
        0xEB, 2,    0x31, 0xC0, 0x45, 0x89, 0x28, 0x5B, 0x41, 0x5D, 0xC3,
    };
    auto *code = static_cast<std::uint8_t *>(
        VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    CHECK(code);
    std::memcpy(code, branch, sizeof(branch));
    eligibility = reinterpret_cast<Eligibility>(code);
    // Executable stat thunk: preserve RBX, load its tracker slot at +15 just
    // like the game's prologue, then tail-call the isolated tracking service.
    auto *stat_code = code + 128;
    std::memset(stat_code, 0x90, 15);
    stat_code[0] = 0x53;
    rip_load(stat_code + 15, code + 256);
    stat_code[17] = 0x1D; // MOV RBX rather than RCX
    stat_code[22] = 0x5B;
    stat_code[23] = 0x48;
    stat_code[24] = 0xB8;
    put(stat_code + 25, reinterpret_cast<std::uintptr_t>(&tracking_stat_stub));
    stat_code[33] = 0xFF;
    stat_code[34] = 0xE0;
    put(code + 256, tracking.data());
    FlushInstructionCache(GetCurrentProcess(), code, 4096);

    local_call[0]    = 0xE8;
    const auto delta = reinterpret_cast<std::intptr_t>(&local_context) -
                       reinterpret_cast<std::intptr_t>(local_call.data() + 5);
    CHECK(delta >= INT32_MIN && delta <= INT32_MAX);
    put(local_call.data() + 1, static_cast<std::int32_t>(delta));
    rip_load(session_load.data(), &session_slot);
    rip_load(progression_load.data(), &progression_slot);
    rip_load(service_load.data(), &service_slot);
    game::Addresses a;
    a.gameplay_update            = 1;
    a.local_player_context_call  = reinterpret_cast<std::uintptr_t>(local_call.data());
    a.has_access_id              = reinterpret_cast<std::uintptr_t>(&has_access);
    a.reward_session_state       = reinterpret_cast<std::uintptr_t>(session_load.data());
    a.reward_is_multiplayer      = reinterpret_cast<std::uintptr_t>(&in_multiplayer);
    a.reward_player_progression  = reinterpret_cast<std::uintptr_t>(progression_load.data());
    a.notoriety_perks_refresh    = reinterpret_cast<std::uintptr_t>(&refresh);
    a.notoriety_perk_eligibility = reinterpret_cast<std::uintptr_t>(code + 13);
    a.execute_reward_list        = reinterpret_cast<std::uintptr_t>(&execute);
    a.player_awards_service      = reinterpret_cast<std::uintptr_t>(service_load.data());
    a.award_achievement          = reinterpret_cast<std::uintptr_t>(&award);
    a.tracking_stat              = reinterpret_cast<std::uintptr_t>(stat_code);
    // Distinct executable sites for installing the four UI callbacks. The
    // scenarios below exercise their production logic against isolated UI data.
    for (std::size_t i = 0; i < 4; ++i) {
        std::memset(code + 512 + i * 64, 0x90, 32);
        code[544 + i * 64] = 0xC3;
    }
    a.reward_node_state      = reinterpret_cast<std::uintptr_t>(code + 512);
    a.progression_tree_clear = reinterpret_cast<std::uintptr_t>(code + 576);
    a.notoriety_ui_bar       = reinterpret_cast<std::uintptr_t>(code + 640);
    a.notoriety_ui_detail    = reinterpret_cast<std::uintptr_t>(code + 704);
    CHECK(hooks::HookTraits<Tag>::install(a));

    put(context.data() + 40, player_id);
    progression[0x1F0] = 1;
    put(progression.data() + 0x1F8, std::uintptr_t {1});
    const auto original_progression = progression;
    const auto original_tracking    = tracking;
    hooks::registry().set_enabled<Tag>(false);
    tick();
    CHECK(refreshes == 0 && rewards == 0 && awards == 0);
    player_ready = true;
    tick();
    CHECK(refreshes == 0 && rewards == 0 && awards == 0);
    hooks::registry().set_enabled<Tag>(true);
    tick();
    CHECK(active_perks.size() == 6 && rewards == 11 && awards == 0);
    CHECK(progression == original_progression && tracking == original_tracking);
    // UI ownership is independent of the unchanged contract counters. Every
    // whitelisted reward is displayed as unlocked only once its flag is owned.
    std::array<std::uint8_t, 224> ui_node {};
    std::array<std::uint8_t, 32>  resource {};
    put(ui_node.data() + 208, resource.data());
    // Real CNomadDbObjectNamed header layout, not a stub that puts the key
    // wherever the implementation reads. +08h is hidSingleObject; hidName
    // is +14h and the archive's hidKey is +18h (native reflection 4492E0).
    put(resource.data() + 8, std::uint32_t {0x11223344});
    put(resource.data() + 20, std::uint32_t {467401571});
    mem::Registers ui {};
    ui.rsi = reinterpret_cast<std::uintptr_t>(ui_node.data());
    for (const auto key : hooks::online_rewards::data::reward_nodes) {
        put(resource.data() + 24, key);
        ui.rdi = 4;
        hooks::online_rewards::RewardNodeState {}(ui);
        CHECK(ui.rdi == 3);
    }
    put(resource.data() + 24, std::uint32_t {42});
    put(resource.data() + 8, hooks::online_rewards::data::reward_nodes[0]);
    ui.rdi = 4;
    hooks::online_rewards::RewardNodeState {}(ui);
    CHECK(ui.rdi == 4); // neither a non-reward key nor a matching +08h field counts
    put(resource.data() + 8, std::uint32_t {0x11223344});
    put(resource.data() + 24, hooks::online_rewards::data::reward_nodes[0]);
    unlocked[player_id].erase("AccessId.4247744898");
    hooks::online_rewards::RewardNodeState {}(ui);
    CHECK(ui.rdi == 4); // no premature unlock before the real grant
    unlocked[player_id].insert("AccessId.4247744898");
    hooks::registry().config<Tag>().contracts.store(false);
    hooks::online_rewards::RewardNodeState {}(ui);
    CHECK(ui.rdi == 4);
    hooks::registry().config<Tag>().contracts.store(true);
    ui.rdx = 0;
    hooks::online_rewards::NotorietyBar {}(ui);
    CHECK(ui.rdx == 12500);
    ui.rdx = 25000;
    hooks::online_rewards::NotorietyBar {}(ui);
    CHECK(ui.rdx == 25000);
    std::array<std::uint8_t, 240> detail {};
    std::array<std::uint8_t, 64>  descriptor {};
    put(detail.data() + 232, descriptor.data());
    put(descriptor.data() + 56, std::uint32_t {4});
    ui.r13 = reinterpret_cast<std::uintptr_t>(detail.data());
    for (std::uint32_t i = 0; i < 6; ++i) {
        put(descriptor.data(), i);
        ui.rbx = thresholds[i];
        ui.rax = 0;
        hooks::online_rewards::NotorietyDetail {}(ui);
        CHECK(ui.rax == thresholds[i]);
    }
    put(descriptor.data() + 56, std::uint32_t {3});
    ui.rax = 123;
    hooks::online_rewards::NotorietyDetail {}(ui);
    CHECK(ui.rax == 123); // other currencies keep their real requirements
    hooks::registry().set_enabled<Tag>(false);
    ui.rdx = 0;
    hooks::online_rewards::NotorietyBar {}(ui);
    CHECK(ui.rdx == 0);
    hooks::online_rewards::RewardNodeState {}(ui);
    CHECK(ui.rdi == 4);
    hooks::registry().set_enabled<Tag>(true);

    // Crash regression: a popup still references a node as a tree is rebuilt.
    // Clear only references to dying nodes, before their storage is released;
    // a popup pointing elsewhere must retain its selection.
    std::array<std::uint8_t, 264> tree {};
    std::array<std::uint8_t, 24>  popup {}, other_popup {};
    std::array<std::uint8_t *, 2> nodes {ui_node.data(), resource.data()};
    std::array<std::uint8_t *, 2> popups {popup.data(), other_popup.data()};
    std::array<std::uint8_t *, 1> roots {descriptor.data()};
    put(tree.data() + 184, roots.data());
    put(tree.data() + 192, std::uint32_t {1});
    put(tree.data() + 200, nodes.data());
    put(tree.data() + 208, std::uint32_t {2});
    put(tree.data() + 232, ui_node.data());
    put(tree.data() + 240, descriptor.data());
    put(tree.data() + 248, popups.data());
    put(tree.data() + 256, std::uint32_t {2});
    put(popup.data() + 16, resource.data());
    put(other_popup.data() + 16, context.data());
    ui.rcx = reinterpret_cast<std::uintptr_t>(tree.data());
    hooks::online_rewards::TreeClear {}(ui);
    CHECK(hooks::online_rewards::read<std::uintptr_t>(popup.data() + 16) == 0);
    CHECK(hooks::online_rewards::read<std::uintptr_t>(tree.data() + 232) == 0);
    CHECK(hooks::online_rewards::read<std::uintptr_t>(tree.data() + 240) == 0);
    CHECK(hooks::online_rewards::read<std::uint8_t *>(other_popup.data() + 16) == context.data());
    CHECK(nodes[0] == ui_node.data() && nodes[1] == resource.data());
    // All six real CMP/JB paths, and an unrelated descriptor, at multiple
    // scores. Verify the callback never modifies the score register.
    for (const auto key : keys) {
        for (const auto score : {0U, 2000U, 100000U}) {
            const std::array<std::uint32_t, 4> record {0, 0, 12500, key};
            std::uint32_t                      observed = UINT32_MAX;
            CHECK(eligibility(record.data(), score, &observed));
            CHECK(observed == score);
        }
    }
    const std::array<std::uint32_t, 4> unrelated {0, 0, 12500, 42};
    std::uint32_t                      observed = UINT32_MAX;
    CHECK(!eligibility(unrelated.data(), 0, &observed) && observed == 0);
    tick();
    CHECK(refreshes == 1 && rewards == 11);

    // No platform requests before both persisted-stat readiness flags and the
    // native awards backend are present. One unrelated award stays untouched.
    for (std::size_t i = 0; i < award_objects.size(); ++i) {
        put(award_objects[i].data() + 32, static_cast<std::uint32_t>(31 + i));
        put(award_objects[i].data() + 36, static_cast<std::uint32_t>(31 + i));
        award_pointers[i] = award_objects[i].data();
    }
    service[8] = 1;
    put(service.data() + 16, award_pointers.data());
    put(service.data() + 24, std::uint32_t {4});
    put(service.data() + 32, std::uintptr_t {1});
    tick();
    CHECK(awards == 0);
    tracking[26481] = tracking[26482] = 1;
    achievement_samples[33]           = 1; // Piggyback already earned
    tick();
    CHECK(awards == 2 && (submitted == std::vector<std::uint32_t> {32, 34}));
    now += 30000;
    tick();
    CHECK(awards == 2);
    // Clear all stub achievements (new profile) without changing service or
    // entity addresses. Native awards can also record offline without a platform
    // backend; its normal synchronization handles submission when available.
    achievement_samples.clear();
    put(service.data() + 32, std::uintptr_t {0});
    now += 30000;
    tick();
    CHECK(awards == 5);
    put(service.data() + 32, std::uintptr_t {1});

    // An invasion is still base mode 0. Keep all six perks eligible without
    // granting missing items/achievements during the online session.
    invaded = true;
    unlocked.clear();
    achievement_samples.clear();
    now += 30000;
    tick();
    CHECK(active_perks.size() == 6 && refreshes == 1 && rewards == 11 && awards == 5);
    const std::array<std::uint32_t, 4> known {0, 0, 500, keys[0]};
    CHECK(eligibility(known.data(), 0, &observed) && observed == 0);
    CHECK(eligibility(known.data(), 500, &observed) && observed == 500);
    invaded = false;
    tick();
    CHECK(active_perks.size() == 6 && refreshes == 1);
    // Teardown/transition gap: rebuild the unlocked perks when the next world
    // is multiplayer and reuses the very same object address.
    player_ready = false;
    tick();
    invaded      = true;
    player_ready = true;
    tick();
    CHECK(active_perks.size() == 6 && refreshes == 2);
    // Explicitly disabling must still restore normal eligibility online,
    // including a disable requested while no player is loaded.
    player_ready = false;
    tick();
    hooks::registry().config<Tag>().notoriety.store(false);
    player_ready = true;
    tick();
    CHECK(active_perks.empty());
    put(progression.data() + 0x170, std::uint32_t {2000});
    refresh(progression.data(), false, false);
    CHECK(active_perks.size() == 2);
    hooks::registry().config<Tag>().notoriety.store(true);
    tick();
    CHECK(active_perks.size() == 6);
    hooks::registry().set_enabled<Tag>(false);
    tick();
    CHECK(active_perks.size() == 2);
    CHECK(hooks::online_rewards::read<std::uint32_t>(progression.data() + 0x170) == 2000);
    invaded = false;

    // Sub-options, invalid entity, deferred reward service and same-ID save
    // replacement: only missing bundles are retried, never repeatedly granted.
    hooks::registry().config<Tag>().notoriety.store(false);
    hooks::registry().config<Tag>().achievements.store(false);
    hooks::registry().set_enabled<Tag>(true);
    unlocked.clear();
    const auto before = rewards;
    put(context.data() + 40, UINT64_MAX);
    tick();
    CHECK(rewards == before);
    put(context.data() + 40, player_id);
    reward_ready = false;
    tick();
    CHECK(rewards == before);
    reward_ready = true;
    tick();
    CHECK(rewards == before + 8);
    tick();
    CHECK(rewards == before + 8);
    unlocked.clear();
    tick();
    CHECK(rewards == before + 16);
    hooks::registry().config<Tag>().contracts.store(false);
    unlocked.clear();
    tick();
    CHECK(rewards == before + 16);
    hooks::registry().config<Tag>().achievements.store(true);
    tick();
    CHECK(rewards == before + 19);
    // Perks remain unlocked in every mode, while item/achievement grants
    // stay excluded outside SP even if the network stub says no peers.
    hooks::registry().config<Tag>().notoriety.store(true);
    for (const auto mode : {1U, 2U, 3U, 4U, 5U, 6U, 7U, 9U}) {
        put(session.data() + 44, mode);
        unlocked.clear();
        tick();
        CHECK(rewards == before + 19 && active_perks.size() == 6);
        CHECK(eligibility(known.data(), 0, &observed) && observed == 0);
    }
    session_slot = nullptr;
    tick();
    CHECK(rewards == before + 19 && active_perks.size() == 6);
    session_slot = session.data();
    put(session.data() + 44, std::uint32_t {0});
    CHECK(!invalid_call);
    // The test services never write contract/notoriety tracking. Apart from
    // the two readiness bytes, the complete buffer must remain byte-identical.
    auto expected_tracking   = original_tracking;
    expected_tracking[26481] = expected_tracking[26482] = 1;
    CHECK(tracking == expected_tracking);
    auto expected_progression = original_progression;
    put(expected_progression.data() + 0x170, std::uint32_t {2000});
    CHECK(progression == expected_progression);
    std::puts(
        "PASS: real CMP/JB hook preserves score; six-perk whitelist; perks retained across invasions/modes/teardown; explicit disable restores earned eligibility; exact vanilla bundles and entity; reward ownership UI and notoriety graphics; popup selection detached before node destruction; save replacement/retries/dedup; three native achievement IDs including offline backend, existing awards skipped, profile readiness; no counter/notoriety writes");
    // The installed hook still owns its executable source until destruction.
    hooks::online_rewards::g_perk_hook.reset();
    for (auto &hook : hooks::online_rewards::g_ui_hooks) {
        hook.reset();
    }
    VirtualFree(code, 0, MEM_RELEASE);
    return 0;
}
