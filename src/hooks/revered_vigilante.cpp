// Reputation deltas from Blasman's Revered Vigilante mod.
// https://www.nexusmods.com/watchdogs/mods/406
#include "hooks/revered_vigilante.hpp"

#include <cstring>

#include <atomic>

#include "logger.hpp"

#include "hooks/hooks.hpp"
#include "mem/hook.hpp"

namespace hooks {
    namespace {
        using Tag = game::ReveredVigilanteHook;
        mem::MidHook      g_incident_hook;
        std::atomic<bool> g_reported {false};

        struct IncidentRule {
            std::uint32_t    name_hash; // CRC32 of the full HeatReputation.* name
            std::int32_t     award;
            std::string_view name;
        };

        constexpr std::array<IncidentRule, 10> incident_rules {{
            {0xD3141C97, 0, "CarJacking"},
            {0xB015A9CF, 0, "GunShot"},
            {0x56712159, 0, "GunShotInPanic"},
            {0x4A38982B, 0, "RepAimedByGun"},
            {0xD13E9E43, 0, "RepStealCar"},
            {0xFF0A45DA, 0, "ShopRobbed"},
            {0x817DA786, 0, "UnholsteredGun"},
            {0x76B5B5AE, 1, "CivilianInjured"},
            // The mod's actual data is +3 here; its README incorrectly says +2.
            {0x858CE02B, 3, "CivilianKilledbyCar"},
            {0x30779A69, 3, "KilledCivilian"},
        }};

        struct AdjustIncident {
            static constexpr std::string_view name = "ReveredVigilante";

            void operator()(mem::Registers &regs) const {
                if (!registry().enabled<Tag>()) {
                    return;
                }
                const auto resource = game::is_vmpless()
                    ? *reinterpret_cast<const std::uintptr_t *>(regs.rsp + 0x370) : regs.r12;
                if (!resource) {
                    return;
                }
                // The central incident handler has already checked tracking,
                // local-player ownership and cooldown, then loaded iReputationAwarded
                // from resource+0x28 into ESI. Match hidName, not the display text
                // or a broad negative-value rule: police and mission incidents stay intact.
                std::uint32_t name_hash;
                std::memcpy(&name_hash,
                            reinterpret_cast<const void *>(resource + 0x14),
                            sizeof(name_hash));
                for (const auto &rule : incident_rules) {
                    if (name_hash != rule.name_hash) {
                        continue;
                    }
                    auto &delta = game::is_vmpless() ? regs.rax : regs.rsi;
                    const auto original = static_cast<std::int32_t>(delta);
                    delta = static_cast<std::uint32_t>(rule.award);
                    // Only the working register changes. Normal difficulty/rank
                    // scaling, HUD, clamping and progression persistence follow.
                    if (!g_reported.exchange(true, std::memory_order_relaxed)) {
                        log::get()->info("ReveredVigilante: {} reputation {} -> {}",
                                         rule.name,
                                         original,
                                         rule.award);
                    }
                    return;
                }
            }
        };
    } // namespace

    auto HookTraits<game::ReveredVigilanteHook>::install(const Addrs &addrs) -> bool {
        auto hook = mem::make_hook<AdjustIncident>(*addrs.reputation_incident_delta);
        if (!hook) {
            log::get()->error("ReveredVigilante: {}", hook.error());
            return false;
        }
        g_incident_hook = std::move(*hook);
        log::get()->info("ReveredVigilante: ten civilian incident overrides installed");
        return true;
    }
} // namespace hooks
