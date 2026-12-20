#pragma once

namespace fsr_sr {
    struct Frame;
}

namespace xess_sr {
    // The shared SR bridge drains the queue before resize, device changes and shutdown.
    auto record(const fsr_sr::Frame &frame) -> bool;
    void shutdown();
} // namespace xess_sr
