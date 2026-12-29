#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

#include <algorithm>
#include <array>
#include <mutex>
#include <optional>

#include <Windows.h>

namespace dxr_lab {
    using Direction = std::array<float, 3>;

    // Workers can prepare light data concurrently. Copy values only; never
    // retain render-job pointers or call the renderer from the light hook.
    class DirectionalLight {
        // Bridge brief gaps in game lighting, measured from the last good sample.
        static constexpr ULONGLONG max_age_ms = 2000;
        std::mutex mutex_;
        Direction  direction_ {};
        ULONGLONG  tick_ {};
        bool       valid_ {};

      public:
        void capture(std::uintptr_t light, std::uintptr_t transform) {
            if (!light || !transform)
                return;
            std::uint32_t type;
            std::memcpy(&type, reinterpret_cast<const void *>(light + 8), sizeof(type));
            if (type != 0) // Local lights share the same writer.
                return;
            Direction d;
            std::memcpy(d.data(), reinterpret_cast<const void *>(transform + 0x14), sizeof(d));
            // Deferred lighting uses dot(normal, -LightDirection). Shadow rays
            // point from the receiver to the light, in the same Z-up world.
            const float length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (!std::isfinite(length) || length <= 1e-5f)
                return;
            for (float &value : d)
                value = -value / length;
            const std::scoped_lock lock(mutex_);
            direction_ = d;
            valid_     = true;
            tick_      = GetTickCount64();
        }
        auto read() -> std::optional<Direction> {
            const std::scoped_lock lock(mutex_);
            if (!valid_ || GetTickCount64() - tick_ > max_age_ms)
                return std::nullopt;
            return direction_;
        }
        void clear() {
            const std::scoped_lock lock(mutex_);
            valid_ = false;
        }
    };
    inline DirectionalLight game_light;
} // namespace dxr_lab
