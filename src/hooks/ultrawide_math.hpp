#pragma once

#include <cmath>

#include <numbers>

namespace hooks::ultrawide {
    inline constexpr float native_aspect = 16.0f / 9.0f;

    // A single multiplier drives both the camera and its UI compensations.
    // Unknown, minimised, 16:9 and narrower modes retain the original framing.
    inline auto aspect_multiplier(int width, int height) -> float {
        if (width <= 0 || height <= 0) {
            return 1.0f;
        }
        const float multiplier =
            static_cast<float>(width) / static_cast<float>(height) / native_aspect;
        return multiplier > 1.0f ? multiplier : 1.0f;
    }

    inline auto valid_fov(float radians) -> bool {
        return std::isfinite(radians) && radians > 0.0f && radians < std::numbers::pi_v<float>;
    }

    // Hor+: preserve the 16:9 vertical FOV and reveal more at the sides.
    inline auto widen_degrees(float degrees, float multiplier) -> float {
        const float radians = degrees * (std::numbers::pi_v<float> / 180.0f);
        if (multiplier <= 1.0f || !valid_fov(radians)) {
            return degrees;
        }
        return 2.0f * std::atan(std::tan(radians * 0.5f) * multiplier) *
               (180.0f / std::numbers::pi_v<float>);
    }

    // UI code expects the original horizontal FOV, in radians.
    inline auto restore_radians(float radians, float multiplier) -> float {
        if (multiplier <= 1.0f || !valid_fov(radians)) {
            return radians;
        }
        return 2.0f * std::atan(std::tan(radians * 0.5f) / multiplier);
    }
} // namespace hooks::ultrawide
