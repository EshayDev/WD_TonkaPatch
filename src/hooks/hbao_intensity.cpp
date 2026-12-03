// Native equivalent of amamayala's doubled HBAO+ power adjustment.
// https://www.nexusmods.com/watchdogs/mods/515
#include "hooks/hbao_intensity.hpp"

#include <cmath>
#include <cstring>

#include <atomic>
#include <utility>

#include <Hooking.Patterns.h>

#include "logger.hpp"

#include "hooks/hooks.hpp"
#include "mem/hook.hpp"
#include "win32/pe.hpp"

namespace hooks {
    namespace {
        using Tag = game::HbaoIntensityHook;
        mem::MidHook               g_power_hook;
        std::atomic<float>         g_last_intensity {-1.0f};
        std::atomic<std::uint64_t> g_uploads {0}, g_last_upload {0};

        // After the SDK copies a constant buffer into its successfully mapped
        // D3D11 resource, before Unmap submits it. RDI is the buffer descriptor,
        // RSI is the CPU source, and memmove returns the mapped destination in RAX.
        constexpr std::string_view power_pattern =
            "44 8B 07 48 8B 4C 24 30 48 8B D6 E8 ? ? ? ? 4C 8B 1B 48 8B 57 08 45 33 C0 48 8B CB 41 FF 53 78";
        constexpr std::ptrdiff_t power_store_offset = 0x10;
        constexpr std::uint32_t  global_buffer_size = 80;
        constexpr std::size_t    power_offset       = 0x3C; // cb0[3].w in the final AO shader

        struct AdjustPower {
            static constexpr std::string_view name = "HbaoIntensity";

            void operator()(mem::Registers &regs) const {
                if (regs.rdi == 0 || regs.rsi == 0 || regs.rax == 0 ||
                    mem::read<std::uint32_t>(regs.rdi) != global_buffer_size) {
                    return;
                }
                g_uploads.fetch_add(1, std::memory_order_relaxed);
                g_last_upload.store(GetTickCount64(), std::memory_order_relaxed);
                const float intensity =
                    registry().enabled<Tag>() ? registry().config<Tag>().intensity.get() : 1.0f;
                const float power    = mem::read<float>(regs.rsi + power_offset);
                const float adjusted = power * intensity;
                if (!std::isfinite(power) || !std::isfinite(adjusted)) {
                    return;
                }
                // Change only the mapped GPU copy. The SDK's cached CPU value
                // stays original, so live edits take effect on every upload and
                // repeated frames cannot compound the multiplier. Other buffer
                // sizes, blur taps and all shader instructions stay untouched.
                if (intensity != 1.0f) {
                    std::memcpy(reinterpret_cast<void *>(regs.rax + power_offset),
                                &adjusted,
                                sizeof(adjusted));
                }
                if (g_last_intensity.load(std::memory_order_relaxed) != intensity &&
                    g_last_intensity.exchange(intensity, std::memory_order_relaxed) != intensity) {
                    log::get()->info("HbaoIntensity: GPU upload, power {} -> {} ({}x intensity)",
                                     power,
                                     adjusted,
                                     intensity);
                }
            }
        };
    } // namespace

    void HookTraits<game::HbaoIntensityHook>::on_reload(const Config &config) {
        const auto last = g_last_upload.load(std::memory_order_relaxed);
        log::get()->info(
            "HbaoIntensity: reloaded intensity {}x, SDK uploads {}, last upload {} ms ago",
            config.intensity.get(),
            g_uploads.load(std::memory_order_relaxed),
            last ? GetTickCount64() - last : 0);
    }

    auto HookTraits<game::HbaoIntensityHook>::install(const Addrs & /*addrs*/) -> bool {
        const auto module = GetModuleHandleW(L"GFSDK_SSAO.win64.dll");
        if (module == nullptr) {
            log::get()->error("HbaoIntensity: GFSDK_SSAO.win64.dll is not loaded");
            return false;
        }
        const auto text = win32::find_section(module, ".text");
        if (!text || !text->is_executable()) {
            log::get()->error("HbaoIntensity: HBAO+ library has no executable .text section");
            return false;
        }
        auto matches = hook::make_range_pattern(text->base, text->end(), power_pattern);
        if (matches.size() != 1) {
            log::get()->error("HbaoIntensity: unsupported HBAO+ library ({} buffer-upload matches)",
                              matches.size());
            return false;
        }
        const auto site = reinterpret_cast<std::uintptr_t>(matches.get_first(power_store_offset));
        auto       hook = mem::make_hook<AdjustPower>(site);
        if (!hook) {
            log::get()->error("HbaoIntensity: {}", hook.error());
            return false;
        }
        g_power_hook = std::move(*hook);
        log::get()->info("HbaoIntensity: upload hook installed at GFSDK_SSAO+0x{:X}, intensity {}x",
                         site - reinterpret_cast<std::uintptr_t>(module),
                         registry().config<Tag>().intensity.get());
        return true;
    }
} // namespace hooks
