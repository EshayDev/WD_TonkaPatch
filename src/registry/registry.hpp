#pragma once

#include <cstddef>

#include <algorithm>
#include <atomic>
#include <concepts>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include <mini/ini.h>

#include "logger.hpp" // IWYU pragma: keep

#include "diagnostics/crash_journal.hpp"
#include "diagnostics/hook_context.hpp"
#include "diagnostics/seh_guard.hpp"
#include "game/addresses.hpp"
#include "registry/hook_traits.hpp"
#include "registry/parsers.hpp"

// Every hook is a tag type with a HookTraits<Tag> specialization giving its
// name, INI section, required/optional patterns, Config and install(). The
// registry owns each hook's config and enabled/installed flags, installs the
// hooks in list order and re-reads the INI on hot reload.
namespace hooks {
    template<typename... Tags>
    struct hook_list {};

    template<typename Tag>
    concept ValidHook = requires(mINI::INIStructure &ini, const game::Addresses &addrs) {
        { HookTraits<Tag>::name } -> std::convertible_to<std::string_view>;
        { HookTraits<Tag>::section } -> std::convertible_to<std::string_view>;
        { HookTraits<Tag>::required_patterns };
        { HookTraits<Tag>::optional_patterns };
        { std::declval<typename HookTraits<Tag>::Config &>().load_all(ini) } -> std::same_as<void>;
        { HookTraits<Tag>::install(addrs) } -> std::same_as<bool>;
    };

    namespace detail {
        template<typename Tag>
        struct HookState {
            HookTraits<Tag>::Config config;
            std::atomic<bool>       enabled {true};
            // Written on the init thread, read on the watcher thread during reload.
            std::atomic<bool> installed {false};
        };

        // The scan name for a pattern field, so a missing optional pattern is
        // reported as something the user can find in the log.
        inline auto pattern_name(std::optional<std::uintptr_t> game::Addresses::*field)
            -> std::string_view {
            for (const auto &entry : game::scan_entries) {
                if (entry.field == field) {
                    return entry.name;
                }
            }
            return "<unscanned>";
        }

        template<typename Tag>
        constexpr auto enabled_by_default() -> bool {
            if constexpr (requires { HookTraits<Tag>::enabled_by_default; }) {
                return HookTraits<Tag>::enabled_by_default;
            } else {
                return true;
            }
        }

        template<typename Tag>
        constexpr auto enabled_key() -> std::string_view {
            if constexpr (requires { HookTraits<Tag>::enabled_key; }) {
                return HookTraits<Tag>::enabled_key;
            } else {
                return "Enabled";
            }
        }
    } // namespace detail

    template<typename List>
    class Registry;

    template<typename... Tags>
    class Registry<hook_list<Tags...>> {
        static_assert((ValidHook<Tags> && ...), "HookTraits<Tag> is missing a required member");

        std::tuple<detail::HookState<Tags>...> states_;

        template<typename Tag, typename Self>
        auto state(this Self &&self) -> auto & {
            return std::get<detail::HookState<Tag>>(std::forward<Self>(self).states_);
        }

        // `Enabled` (or a custom key) in the hook's section; an empty section means always on.
        // A deleted key falls back to the default rather than keeping the old value.
        template<typename Tag>
        void load(mINI::INIStructure &ini) {
            using T = HookTraits<Tag>;
            state<Tag>().config.load_all(ini);

            bool on = true;
            if constexpr (requires { T::enabled_from_config(state<Tag>().config); }) {
                on = T::enabled_from_config(state<Tag>().config);
            } else if (!T::section.empty()) {
                const auto sec = ini.get(std::string(T::section));
                const auto key = std::string(detail::enabled_key<Tag>());
                on             = sec.has(key) ? default_parser<bool> {}(sec.get(key))
                                             : detail::enabled_by_default<Tag>();
            }
            set_enabled<Tag>(on);
        }

        // Dormant render hooks need to be armed before the game creates its
        // resources, even when the first INI selects Off.
        template<typename Tag>
        static constexpr auto install_when_disabled() -> bool {
            if constexpr (requires { HookTraits<Tag>::install_when_disabled; })
                return HookTraits<Tag>::install_when_disabled;
            return false;
        }

        template<typename Tag>
        auto install_one(const game::Addresses &addrs) -> bool {
            using T = HookTraits<Tag>;

            if (!enabled<Tag>() && !install_when_disabled<Tag>()) {
                log::get()->info("Hook '{}': disabled", T::name);
                return false;
            }
            if (!std::ranges::all_of(T::required_patterns,
                                     [&](auto f) -> bool { return (addrs.*f).has_value(); })) {
                log::get()->warn("Hook '{}': missing required patterns, skipping", T::name);
                set_enabled<Tag>(false);
                return false;
            }

            diagnostics::set_current_hook_name(T::name);
            const bool ok = diagnostics::guarded_install(
                [](const void *raw) -> bool {
                    return T::install(*static_cast<const game::Addresses *>(raw));
                },
                &addrs,
                T::name);
            diagnostics::set_current_hook_name({});

            if (!ok) {
                log::get()->warn("Hook '{}': install failed", T::name);
                set_enabled<Tag>(false);
                return false;
            }

            set_installed<Tag>(true);
            log::get()->info("Hook '{}': installed", T::name);
            // A missing optional pattern is not a failure, but part of the
            // hook is inactive, and saying so beats a feature that looks broken.
            for (auto f : T::optional_patterns) {
                if (!(addrs.*f).has_value()) {
                    log::get()->warn("Hook '{}': optional pattern '{}' not found, "
                                     "part of this hook is inactive",
                                     T::name,
                                     detail::pattern_name(f));
                }
            }
            diagnostics::crash_journal::write_hook_installed(T::name);
            return true;
        }

        // Runs on the watcher thread, where the hook-name context is otherwise
        // unset, so bytes patched here are still attributed in the patch registry.
        template<typename Tag>
        void notify_reload() {
            if constexpr (HasOnReload<Tag>) {
                if (installed<Tag>() && (enabled<Tag>() || install_when_disabled<Tag>())) {
                    diagnostics::set_current_hook_name(HookTraits<Tag>::name);
                    HookTraits<Tag>::on_reload(config<Tag>());
                    diagnostics::set_current_hook_name({});
                }
            }
        }

      public:
        void install_all(const game::Addresses &addrs, mINI::INIStructure &ini) {
            (load<Tags>(ini), ...);

            const int enabled_count   = (static_cast<int>(enabled<Tags>()) + ...);
            const int installed_count = (static_cast<int>(install_one<Tags>(addrs)) + ...);

            log::get()->info("Initialization complete: {} hooks installed, {} enabled ({} total)",
                             installed_count,
                             enabled_count,
                             sizeof...(Tags));
        }

        void reload(mINI::INIStructure &ini) {
            log::get()->info("Config reload...");
            (load<Tags>(ini), ...);
            (notify_reload<Tags>(), ...);
            log::get()->info("Config reloaded");
        }

        template<typename Tag>
        [[nodiscard]] auto enabled() const -> bool {
            return state<Tag>().enabled.load(std::memory_order_relaxed);
        }

        template<typename Tag>
        void set_enabled(bool val) {
            state<Tag>().enabled.store(val, std::memory_order_relaxed);
        }

        template<typename Tag>
        [[nodiscard]] auto installed() const -> bool {
            return state<Tag>().installed.load(std::memory_order_relaxed);
        }

        template<typename Tag>
        void set_installed(bool val) {
            state<Tag>().installed.store(val, std::memory_order_relaxed);
        }

        template<typename Tag, typename Self>
        auto config(this Self &&self) -> auto & {
            return std::forward<Self>(self).template state<Tag>().config;
        }
    };
} // namespace hooks
