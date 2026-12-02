#pragma once

#include <cstdint>

#include <d3d11.h>

namespace hooks::frame_stats::buffers {
    void record(const D3D11_BUFFER_DESC &desc, bool initial_data, void *caller, std::int64_t ticks);
    void summary(double tick_ms);
} // namespace hooks::frame_stats::buffers
