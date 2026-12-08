#include "hooks/online_rewards.hpp"

#include <cstring>

#include <algorithm>
#include <atomic>

#include "logger.hpp"

#include "hooks/gameplay_update.hpp"
#include "hooks/hooks.hpp"
#include "hooks/online_rewards_data.hpp"
#include "mem/hook.hpp"

namespace hooks::online_rewards {
    namespace {
        using Tag              = game::OnlineRewardsHook;
        using LocalContext     = const std::uint8_t *(*)();
        using HasAccess        = bool (*)(std::uint64_t, const char *);
        using InMultiplayer    = bool (*)(const std::uint8_t *);
        using RefreshPerks     = void (*)(std::uint8_t *, bool, bool);
        using ExecuteReward    = void (*)(std::uint64_t, const char *);
        using AwardAchievement = void (*)(std::uint8_t *, std::uint8_t *);
        using TrackingStat = bool (*)(std::uint32_t, std::uint32_t, std::uint64_t *, std::uint64_t);

        LocalContext     g_local_context  = nullptr;
        HasAccess        g_has_access     = nullptr;
        InMultiplayer    g_in_multiplayer = nullptr;
        RefreshPerks     g_refresh_perks  = nullptr;
        ExecuteReward    g_execute_reward = nullptr;
        AwardAchievement g_award          = nullptr;
        TrackingStat     g_tracking_stat  = nullptr;
        // Resolved RIP-relative slots, not cached objects: saves, profile
        // changes and world teardown may replace the objects they point to.
        const std::uint8_t *const  *g_session     = nullptr;
        std::uint8_t *const        *g_progression = nullptr;
        std::uint8_t *const        *g_awards      = nullptr;
        const std::uint8_t *const  *g_tracking    = nullptr;
        mem::MidHook                g_perk_hook, g_list_hook;
        // A list that didn't grant its item is retried rarely, not every second.
        std::array<std::uint64_t, data::rewards.size()> g_retry_at {};
        unsigned                                        g_silenced = 0;
        std::array<mem::MidHook, 4> g_ui_hooks;
        std::atomic<bool>           g_ready {false};
        std::uint8_t               *g_last_progression  = nullptr;
        bool                        g_last_override     = false;
        std::uint64_t               g_next_rewards      = 0;
        std::uint64_t               g_next_achievements = 0;
        unsigned                    g_award_readiness   = 0;

        template<typename T>
        auto read(const std::uint8_t *at) -> T {
            T value;
            std::memcpy(&value, at, sizeof(value));
            return value;
        }

        template<typename T>
        void write(std::uint8_t *at, T value) {
            std::memcpy(at, &value, sizeof(value));
        }

        auto rip_target(std::uintptr_t instruction) -> std::uintptr_t {
            const auto *code = reinterpret_cast<const std::uint8_t *>(instruction);
            return instruction + 7 + read<std::int32_t>(code + 3);
        }

        auto single_player() -> bool {
            const auto *session = *g_session;
            if (!session) {
                return false;
            }
            // Same SP modes as IsSinglePlayerGameMode (RVA 223D40). The
            // broader IsInMultiplayer predicate also catches an invasion
            // while the base game mode still says single-player.
            const auto mode = read<std::uint32_t>(session + 0x2C);
            return (mode == 0 || mode == 8) && !g_in_multiplayer(session);
        }

        auto override_perks() -> bool {
            return g_ready.load(std::memory_order_acquire) && registry().enabled<Tag>() &&
                   registry().config<Tag>().notoriety.get();
        }

        struct PerkEligibility {
            static constexpr std::string_view name = "OnlineRewards";
            void                              operator()(mem::Registers &regs) const {
                if (!override_perks()) {
                    return;
                }
                // After cmp r13d,[rbx+8], before JB (RVA 1403F18).
                // R13D remains the REAL score. Only the eligibility branch
                // for a known perk is changed; no score getter/setter or
                // rank calculation is intercepted.
                const auto *perk = game::is_vmpless()
                    ? read<const std::uint8_t *>(reinterpret_cast<const std::uint8_t *>(regs.rsp + 0x30))
                    : reinterpret_cast<const std::uint8_t *>(regs.rbx);
                const auto key = read<std::uint32_t>(perk + 0x0C);
                if (std::ranges::find(data::perks, key) != data::perks.end()) {
                    regs.rflags &= ~std::uint64_t {1}; // clear carry: don't take JB
                }
            }
        };

        struct RewardNodeState {
            static constexpr std::string_view name = "OnlineRewards.NodeState";
            void                              operator()(mem::Registers &regs) const {
                if (!g_ready.load(std::memory_order_acquire) || !registry().enabled<Tag>()) {
                    return;
                }
                // UI tree node in RSI, final visual state in EDI (RVA 115B632).
                // Its resource is the original playerprogressionnode.lib entry.
                const auto *node = reinterpret_cast<const std::uint8_t *>(
                    game::is_vmpless() ? regs.rcx : regs.rsi);
                const auto *resource = read<const std::uint8_t *>(node + 208);
                if (!resource) {
                    return;
                }
                // CNomadDbObjectNamed: +08h is hidSingleObject, NOT the
                // database key. Native reflection registers hidName at +14h
                // and hidKey at +18h (RVA 4492E0).
                const auto key   = read<std::uint32_t>(resource + 0x18);
                const auto found = std::ranges::find(data::reward_nodes, key);
                if (found == data::reward_nodes.end()) {
                    return;
                }
                const auto &reward = data::rewards[found - data::reward_nodes.begin()];
                const auto &config = registry().config<Tag>();
                if (!(reward.achievement ? config.achievements.get() : config.contracts.get())) {
                    return;
                }
                const auto *context = g_local_context();
                const auto  player  = context ? read<std::uint64_t>(context + 0x28) : UINT64_MAX;
                if (player != UINT64_MAX && g_has_access(player, reward.access)) {
                    auto &state = game::is_vmpless() ? regs.rdx : regs.rdi;
                    state = 3; // native UI "unlocked" state; no progression/stat writes
                }
            }
        };

        struct RewardListEvent {
            static constexpr std::string_view name = "OnlineRewards.ListEvent";
            void                              operator()(mem::Registers &regs) const {
                const auto *list = reinterpret_cast<const std::uint8_t *>(regs.r8);
                if (!list || !g_ready.load(std::memory_order_acquire) ||
                    !registry().enabled<Tag>() || !registry().config<Tag>().contracts.get()) {
                    return;
                }
                // CItemList +20h is its "Progression reward" popup. Run lists
                // for rewards we unlock as event 14 (CheatNoFeedback): the same
                // items, no popup, whoever runs the list.
                const auto *popup = read<const std::uint8_t *>(list + 0x20);
                if (!popup || std::ranges::find(data::notifications,
                                                read<std::uint32_t>(popup + 0x18)) ==
                                  data::notifications.end()) {
                    return;
                }
                if (g_silenced++ < 20) {
                    log::get()->info("OnlineRewards: silenced the popup of list {} (event {})",
                                     read<std::uint32_t>(list + 0x18),
                                     static_cast<std::uint32_t>(regs.rdx));
                }
                regs.rdx = 14;
            }
        };

        struct NotorietyBar {
            static constexpr std::string_view name = "OnlineRewards.NotorietyBar";
            void                              operator()(mem::Registers &regs) const {
                if (override_perks()) {
                    // Argument to this menu's progress-bar animator ONLY. The
                    // actual score, rank and every score getter remain intact.
                    regs.rdx = std::max<std::uint32_t>(static_cast<std::uint32_t>(regs.rdx), 12500);
                }
            }
        };

        struct NotorietyDetail {
            static constexpr std::string_view name = "OnlineRewards.NotorietyDetail";
            void                              operator()(mem::Registers &regs) const {
                if (!override_perks()) {
                    return;
                }
                const auto *detail = game::is_vmpless()
                    ? read<const std::uint8_t *>(reinterpret_cast<const std::uint8_t *>(regs.rsp + 0x1E0))
                    : reinterpret_cast<const std::uint8_t *>(regs.r13);
                const auto *descriptor = read<const std::uint8_t *>(detail + 232);
                if (descriptor && read<std::uint32_t>(descriptor + 56) == 4 &&
                    read<std::uint32_t>(descriptor) < data::perks.size()) {
                    // Native SUB EBX,EAX below computes "points still needed".
                    // Equal operands hide that requirement for an unlocked perk.
                    regs.rax = static_cast<std::uint32_t>(game::is_vmpless() ? regs.rcx : regs.rbx);
                }
            }
        };

        void detach_tree_selection(std::uint8_t *owner) {
            const auto   count       = read<std::uint32_t>(owner + 208);
            auto *const *nodes       = read<std::uint8_t *const *>(owner + 200);
            const auto   root_count  = read<std::uint32_t>(owner + 192);
            auto *const *roots       = read<std::uint8_t *const *>(owner + 184);
            const auto   popup_count = read<std::uint32_t>(owner + 256);
            auto *const *popups      = read<std::uint8_t *const *>(owner + 248);
            if (count > 4096 || root_count > 4096 || popup_count > 128) {
                return;
            }
            const auto detach = [&](std::uint8_t *slot) {
                const auto *selected = read<const std::uint8_t *>(slot);
                if (selected &&
                    ((nodes && std::find(nodes, nodes + count, selected) != nodes + count) ||
                     (roots &&
                      std::find(roots, roots + root_count, selected) != roots + root_count))) {
                    write(slot, std::uintptr_t {0});
                }
            };
            // The native tree clear destroys these nodes, but the skill-info
            // popup can retain a raw selection at +10h. The reported dump's
            // null virtual call is its +D0h name lookup (RVA 12E2C3D).
            // Detach references BEFORE freeing the nodes, never dereference a
            // stale node or silently swallow an exception in the UI renderer.
            if (popups) {
                for (std::uint32_t i = 0; i < popup_count; ++i) {
                    if (popups[i]) {
                        detach(popups[i] + 16);
                    }
                }
            }
            detach(owner + 232);
            detach(owner + 240);
        }

        struct TreeClear {
            static constexpr std::string_view name = "OnlineRewards.TreeClear";
            void                              operator()(mem::Registers &regs) const {
                detach_tree_selection(reinterpret_cast<std::uint8_t *>(regs.rcx));
            }
        };

        void achievements(std::uint64_t now) {
            if (now < g_next_achievements) {
                return;
            }
            auto       *service  = *g_awards;
            const auto *tracking = *g_tracking;
            const auto  waiting  = [](unsigned state, const char *reason) {
                if (g_award_readiness != state) {
                    log::get()->info("OnlineRewards: achievements waiting for {}", reason);
                    g_award_readiness = state;
                }
            };
            // These are the native "statistics loaded/ready" flags used by
            // progression. An absent unearned sample is normal, but absent
            // profile data is not a reason to submit an achievement.
            if (!service || !service[8]) {
                waiting(1, "the native award catalog to load");
                return;
            }
            if (!tracking || !tracking[26481] || !tracking[26482]) {
                waiting(2, "persisted profile statistics");
                return;
            }
            const auto   count  = read<std::uint32_t>(service + 0x18);
            auto *const *awards = read<std::uint8_t *const *>(service + 0x10);
            if (!awards || count > 128) {
                waiting(3, "a valid native award catalog");
                return;
            }
            if (g_award_readiness != 4) {
                log::get()->info("OnlineRewards: native achievement catalog ready ({} entries)",
                                 count);
                g_award_readiness = 4;
            }
            bool submitted = false;
            for (std::uint32_t i = 0; i < count; ++i) {
                auto *award = awards[i];
                if (!award) {
                    continue;
                }
                const auto index = read<std::uint32_t>(award + 0x20);
                const auto found =
                    std::ranges::find(data::achievements, index, &data::Achievement::index);
                if (found == data::achievements.end() ||
                    read<std::uint32_t>(award + 0x24) != index) {
                    continue;
                }
                std::uint64_t earned = 0;
                g_tracking_stat(data::achievement_stat, 2, &earned, index);
                if (earned != 0) {
                    continue;
                }
                // Native PlayerAwardsService::Award: submits the platform
                // request, records ONLY Stat_AchievementUnlocked[index],
                // requests persistence and unregisters the award's listeners.
                // It does not increment the online contract statistics.
                g_award(service, award);
                submitted = true;
                log::get()->info(
                    "OnlineRewards: recorded {} through the native achievement service{}",
                    found->name,
                    read<std::uintptr_t>(service + 0x20) ? "" : " (platform sync deferred)");
            }
            // Normally the native local achievement sample prevents another
            // submission. Bound retries if persistence is temporarily delayed.
            g_next_achievements = now + (submitted ? 30000 : 1000);
        }
    } // namespace

    void update(std::uint64_t now) {
        if (!g_ready.load(std::memory_order_acquire)) {
            return;
        }
        const auto *context     = g_local_context();
        const auto  player      = context ? read<std::uint64_t>(context + 0x28) : UINT64_MAX;
        auto       *progression = *g_progression;
        if (player == UINT64_MAX || !progression || !progression[0x1F0] ||
            !read<std::uintptr_t>(progression + 0x1F8)) {
            g_last_progression = nullptr;
            // Rebuild eligibility in the next ready world, even if it reuses
            // the same object. Keep a pending disable across teardown too.
            return;
        }
        const bool forced = override_perks();
        if ((progression != g_last_progression || forced != g_last_override) &&
            (forced || g_last_override)) {
            // Rebuild the derived perk lists on enable/disable/world changes.
            // Both notification/save arguments are false; the native routine
            // sees and reports the original score at +170h, never a fake one.
            g_refresh_perks(progression, false, false);
            log::get()->info(
                "OnlineRewards: {} notoriety perk eligibility ({} active); real score unchanged",
                forced ? "overriding" : "restored normal",
                read<std::uint32_t>(progression + 280));
        }
        g_last_progression = progression;
        g_last_override    = forced;

        if (!registry().enabled<Tag>() || !single_player()) {
            return;
        }
        const auto &config = registry().config<Tag>();
        if (now >= g_next_rewards) {
            g_next_rewards = now + 1000;
            for (std::size_t i = 0; i < data::rewards.size(); ++i) {
                const auto &reward = data::rewards[i];
                if (!(reward.achievement ? config.achievements.get() : config.contracts.get()) ||
                    now < g_retry_at[i] || g_has_access(player, reward.access)) {
                    continue;
                }
                g_retry_at[i] = now + 60000;
                g_execute_reward(player, reward.list);
                const bool unlocked = g_has_access(player, reward.access);
                log::get()->info("OnlineRewards: {} {}",
                                 unlocked ? "unlocked" : "waiting for",
                                 reward.name);
            }
        }
        if (config.achievements.get()) {
            achievements(now);
        }
    }
} // namespace hooks::online_rewards

namespace hooks {
    auto HookTraits<game::OnlineRewardsHook>::install(const Addrs &addrs) -> bool {
        using namespace online_rewards;
        const auto  call = *addrs.local_player_context_call;
        const auto *code = reinterpret_cast<const std::uint8_t *>(call);
        if (*code != 0xE8) {
            return false;
        }
        g_local_context  = reinterpret_cast<LocalContext>(call + 5 + read<std::int32_t>(code + 1));
        g_has_access     = reinterpret_cast<HasAccess>(*addrs.has_access_id);
        g_in_multiplayer = reinterpret_cast<InMultiplayer>(*addrs.reward_is_multiplayer);
        g_refresh_perks  = reinterpret_cast<RefreshPerks>(*addrs.notoriety_perks_refresh);
        g_execute_reward = reinterpret_cast<ExecuteReward>(*addrs.execute_reward_list);
        g_award          = reinterpret_cast<AwardAchievement>(*addrs.award_achievement);
        g_tracking_stat  = reinterpret_cast<TrackingStat>(*addrs.tracking_stat);
        g_session = reinterpret_cast<decltype(g_session)>(rip_target(*addrs.reward_session_state));
        g_progression =
            reinterpret_cast<decltype(g_progression)>(rip_target(*addrs.reward_player_progression));
        g_awards = reinterpret_cast<decltype(g_awards)>(rip_target(*addrs.player_awards_service));
        // mov rbx,[rip+...] in the stat lookup's prologue (RVA B0136F).
        g_tracking = reinterpret_cast<decltype(g_tracking)>(rip_target(*addrs.tracking_stat + 15));

        auto hook = mem::make_hook<PerkEligibility>(*addrs.notoriety_perk_eligibility);
        if (!hook) {
            log::get()->error("OnlineRewards: {}", hook.error());
            return false;
        }
        g_perk_hook           = std::move(*hook);
        const auto install_ui = [&]<typename Functor>(std::size_t index, std::uintptr_t address) {
            auto result = mem::make_hook<Functor>(address);
            if (!result) {
                log::get()->error("OnlineRewards: {}", result.error());
                for (auto &installed : g_ui_hooks) {
                    installed.reset();
                }
                g_perk_hook.reset();
                return false;
            }
            g_ui_hooks[index] = std::move(*result);
            return true;
        };
        if (!install_ui.operator()<RewardNodeState>(0, *addrs.reward_node_state) ||
            !install_ui.operator()<TreeClear>(1, *addrs.progression_tree_clear) ||
            !install_ui.operator()<NotorietyBar>(2, *addrs.notoriety_ui_bar) ||
            !install_ui.operator()<NotorietyDetail>(3, *addrs.notoriety_ui_detail)) {
            return false;
        }
        if (!gameplay_update::install(*addrs.gameplay_update)) {
            for (auto &installed : g_ui_hooks) {
                installed.reset();
            }
            g_perk_hook.reset();
            return false;
        }
        if (addrs.reward_list_event) {
            auto list = mem::make_hook<RewardListEvent>(*addrs.reward_list_event);
            if (list) {
                g_list_hook = std::move(*list);
            } else {
                log::get()->warn("OnlineRewards: {}", list.error());
            }
        }
        g_ready.store(true, std::memory_order_release);
        log::get()->info(
            "OnlineRewards: waiting for player progression; no notoriety or contract-counter edits");
        return true;
    }
} // namespace hooks
