#pragma once

#include <dxgi1_5.h>

struct ID3D12CommandQueue;
struct ID3D12GraphicsCommandList;
namespace streamline_fg {
    struct Inputs;
}

namespace fsr_fg {
    auto create(IDXGIFactory4               *factory,
                ID3D12CommandQueue          *queue,
                HWND                         window,
                const DXGI_SWAP_CHAIN_DESC1 &desc,
                IDXGISwapChain3            **out) -> bool;

    // Record after the backbuffer copy. Present on the same queue before reusing inputs.
    auto
        prepare(ID3D12GraphicsCommandList *list, const streamline_fg::Inputs *inputs, bool generate)
            -> bool;
    void pause();    // After draining the queue, before ResizeBuffers or teardown.
    void shutdown(); // After releasing the caller's swapchain reference.
} // namespace fsr_fg
