#pragma once

namespace fsr_sr {
    struct Frame;
}

namespace xess_sr {
    // The shared SR bridge drains the queue before resize, device changes and shutdown.
    auto ensure_context(const fsr_sr::Frame &frame) -> bool;
    auto record(const fsr_sr::Frame &frame) -> bool;
    void shutdown();
} // namespace xess_sr
