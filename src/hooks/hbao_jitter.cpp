#include "hooks/hbao_jitter.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <array>
#include <atomic>
#include <utility>

#include <Windows.h>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp"

namespace hooks::hbao_jitter {
    namespace {
        // GFSDK_SSAO_InputDepthData in the SDK shipped with Watch_Dogs.
        struct DepthInput {
            std::uint32_t depth_type;
            std::uint32_t padding;
            void         *depth_srv;
            const void   *viewport;
            const float  *projection;
            float         meters_to_view_space_units;
            std::uint32_t tail_padding;
        };
        static_assert(sizeof(DepthInput) == 40);
        static_assert(offsetof(DepthInput, projection) == 24);

        safetyhook::InlineHook g_input_hook;
        bool (*g_jitter_active)() = nullptr;
        std::atomic<bool> g_reported {false};

        auto set_input(void *renderer, const DepthInput *depth, const void *normal) -> int {
            if (depth == nullptr || depth->projection == nullptr || !g_jitter_active()) {
                return g_input_hook.unsafe_call<int>(renderer, depth, normal);
            }

            std::array<float, 16> projection;
            std::memcpy(projection.data(), depth->projection, sizeof(projection));
            // Match DLAA's row-vector perspective projection and subpixel
            // offsets. Preserve other matrix layouts and larger lens shifts.
            if (projection[11] != -1.0f || projection[15] != 0.0f ||
                !std::isfinite(projection[8]) || !std::isfinite(projection[9]) ||
                std::abs(projection[8]) > 0.01f || std::abs(projection[9]) > 0.01f ||
                (projection[8] == 0.0f && projection[9] == 0.0f)) {
                return g_input_hook.unsafe_call<int>(renderer, depth, normal);
            }

            // The SDK only derives depth linearisation and FOV from this
            // matrix; it does not use the jitter offsets. Its strict validator
            // nevertheless rejects them (-7), preventing RenderAO entirely.
            // Supply a synchronous private copy so the scene, depth and DLAA
            // matrices retain their original jitter. No pointer is retained by
            // GFSDK_SSAO_SetInputData.
            projection[8] = projection[9] = 0.0f;
            auto input                    = *depth;
            input.projection              = projection.data();
            const auto status             = g_input_hook.unsafe_call<int>(renderer, &input, normal);
            if (!g_reported.exchange(true, std::memory_order_relaxed)) {
                log::get()->info("DLAA: HBAO+ projection compatibility active (SDK status {})",
                                 status);
            }
            return status;
        }
    } // namespace

    auto install(bool (*jitter_active)()) -> bool {
        if (g_input_hook) {
            return true;
        }
        const auto module = GetModuleHandleW(L"GFSDK_SSAO.win64.dll");
        const auto target =
            module
                ? GetProcAddress(
                      module,
                      "?GFSDK_SSAO_SetInputData@@YA?AW4GFSDK_SSAO_Status@@PEAUGFSDK_SSAO_Renderer@@PEBUGFSDK_SSAO_InputDepthData@@PEBUGFSDK_SSAO_InputNormalData@@@Z")
                : nullptr;
        if (target == nullptr || jitter_active == nullptr) {
            return false;
        }
        g_jitter_active = jitter_active;
        auto hook       = safetyhook::InlineHook::create(reinterpret_cast<void *>(target),
                                                         reinterpret_cast<void *>(&set_input));
        if (!hook) {
            return false;
        }
        g_input_hook = std::move(*hook);
        return true;
    }
} // namespace hooks::hbao_jitter
