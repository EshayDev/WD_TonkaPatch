#include "hooks/anisotropic_filtering.hpp"

#include <cstddef>
#include <cstdint>

#include <string>
#include <utility>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp"

#include "hooks/anisotropic_filtering_policy.hpp"
#include "mem/hook.hpp"
#include "mem/signatures.hpp"

namespace hooks {
    namespace {
        safetyhook::InlineHook g_group_hook;
        mem::MidHook           g_create_hook;
        std::string            g_error;
        bool                   g_configured = false;

        struct GroupContext {
            unsigned requested = 0;
            unsigned changed   = 0;
        };
        thread_local GroupContext *t_group = nullptr;

        struct BeforeCreate {
            static constexpr std::string_view name = "AnisotropicFiltering";

            void operator()(mem::Registers &regs) const {
                // sub_7FFBFDF114C0, immediately before ID3D11Device::CreateSamplerState:
                // rdx = stack-local D3D11_SAMPLER_DESC, r8 = output sampler pointer.
                if (t_group != nullptr && regs.rdx != 0) {
                    auto &desc = *reinterpret_cast<D3D11_SAMPLER_DESC *>(regs.rdx);
                    if (!anisotropic_filtering::is_ordinary_filter(desc.Filter)) {
                        return;
                    }
                    ++t_group->requested;
                    t_group->changed += static_cast<unsigned>(anisotropic_filtering::upgrade(desc));
                }
            }
        };

        auto load_group(std::uintptr_t *group, const char *name, void *xml) -> int {
            GroupContext  context;
            GroupContext *previous = t_group;
            // Every quality variant is constructed inside this call. Aliases
            // later share the resulting sampler objects automatically.
            t_group = name != nullptr && anisotropic_filtering::is_material_sampler(name) ? &context
                                                                                          : nullptr;
            const int result = g_group_hook.call<int>(group, name, xml);
            t_group          = previous;

            if (context.requested != 0) {
                unsigned verified = 0;
                // A group starts with five engine sampler pointers (one per
                // quality). Each engine sampler stores its D3D11 object at +30h.
                for (std::size_t i = 0; i < 5; ++i) {
                    if (group[i] == 0) {
                        continue;
                    }
                    auto *sampler = *reinterpret_cast<ID3D11SamplerState **>(group[i] + 0x30);
                    if (sampler != nullptr) {
                        D3D11_SAMPLER_DESC desc {};
                        sampler->GetDesc(&desc);
                        verified += static_cast<unsigned>(desc.Filter == D3D11_FILTER_ANISOTROPIC &&
                                                          desc.MaxAnisotropy == 16);
                    }
                }
                if (verified != context.requested) {
                    log::get()->warn(
                        "AnisotropicFiltering: {}: {} variant(s) upgraded; only {}/{} verified at 16x",
                        name,
                        context.changed,
                        verified,
                        context.requested);
                } else {
                    log::get()->info(
                        "AnisotropicFiltering: {}: {} variant(s) upgraded; {}/{} verified at 16x",
                        name,
                        context.changed,
                        verified,
                        context.requested);
                }
            }
            return result;
        }

        void arm() {
            // 1.06.329: sampler group XML loader, RVA A64320.
            auto group = patterns::find_unique(
                "AF_SAMPLER_GROUP",
                "40 53 55 56 57 41 54 41 55 41 57 48 83 EC 20 4D 8B F8 48 8B EA "
                "4C 8B E1 48 8B F9 BE 05 00 00 00",
                0);
            // 1.06.329: RVA A615E9 + 0F = A615F8. Match the complete argument
            // setup and call, including the vtable slot and following store.
            auto create = patterns::find_unique(
                "AF_CREATE_SAMPLER",
                "4C 8D 43 30 48 8D 54 24 20 4C 8B 08 48 8B C8 41 FF 91 B8 00 00 00 C6 03 01",
                0x0F);
            if (!group || !create) {
                g_error = !group ? group.error() : create.error();
                return;
            }
            auto mid = mem::make_hook<BeforeCreate>(*create);
            if (!mid) {
                g_error = mid.error();
                return;
            }
            g_create_hook = std::move(*mid);
            auto entry    = safetyhook::InlineHook::create(reinterpret_cast<void *>(*group),
                                                           reinterpret_cast<void *>(&load_group),
                                                           safetyhook::InlineHook::StartDisabled);
            if (!entry) {
                g_create_hook.reset();
                g_error = "could not hook the sampler group loader";
                return;
            }
            g_group_hook = std::move(*entry);
            if (!g_group_hook.enable()) {
                g_group_hook.reset();
                g_create_hook.reset();
                g_error = "could not enable the sampler group hook";
            }
        }
    } // namespace

    auto HookTraits<game::AnisotropicFilteringHook>::install(const Addrs & /*addrs*/) -> bool {
        if (!g_configured) {
            log::get()->info("AnisotropicFiltering: disabled at launch; restart to enable");
            return true;
        }
        if (!g_group_hook || !g_create_hook) {
            log::get()->error("AnisotropicFiltering: {}", g_error);
            return false;
        }
        log::get()->info(
            "AnisotropicFiltering: armed early, 16x for material samplers at every texture quality");
        return true;
    }
} // namespace hooks

namespace early {
    void install_anisotropic_filtering() {
        hooks::g_configured = true;
        hooks::arm();
    }
} // namespace early
