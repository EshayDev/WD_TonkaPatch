#pragma once

#include <cstdint>

#include <array>

struct ID3D12Device;
struct ID3D12Resource;

// DLSS Frame Generation and Reflex through NVIDIA Streamline (manual hooking),
// on the D3D12 swap chain proxy_present owns. Streamline's DLLs and the DLSS-G
// model load at run time from the "streamline" folder next to the ASI.
namespace streamline_fg {
    // One frame's camera, from the matrices the game gives TXAA. Matrices are
    // in clip = M * v form, m[row * 4 + col], without camera jitter.
    struct Camera {
        std::array<float, 16>  view_proj {}; // world -> clip
        std::array<double, 16> reproj {};    // clip -> previous frame's clip
        float                  jitter_x       = 0.0F; // pixels
        float                  jitter_y       = 0.0F;
        bool                   depth_inverted = false;
        bool                   reset          = false; // no history (cut, load)
    };

    struct Inputs {
        ID3D12Resource *depth   = nullptr; // R32_FLOAT
        ID3D12Resource *motion  = nullptr; // R16G16_FLOAT, pixels, previous - current
        ID3D12Resource *hudless = nullptr; // optional
        std::uint32_t   width         = 0;       // depth and motion: the render size
        std::uint32_t   height  = 0;
        std::uint32_t   output_width  = 0; // hudless: the display size
        std::uint32_t   output_height = 0;
        Camera          camera;
    };

    // Select FSR + Reflex or DLSS-G before D3D12CreateDevice. Reuse one
    // Streamline session and native device across same-adapter switches.
    auto start(bool reflex_only) -> bool;
    // Drain the presenter and idle the GPU first. Release the swap chain after.
    void detach();
    // Check before starting XeLL: a failed Reflex disable is not a safe handoff.
    auto reflex_disabled() -> bool;
    // Check Reflex and PCL support, plus DLSS-G only when requested.
    auto attach(ID3D12Device *device) -> bool;
    // Swaps a DXGI factory for Streamline's, whose swap chains generate frames.
    auto upgrade(void **factory) -> bool;
    // Started and attached.
    auto active() -> bool;

    // ---- the game's main thread, around handing the simulated frame to the
    // renderer. after_kick() starts the next frame: Reflex sleeps in it.
    void before_kick();
    auto after_kick() -> bool;

    // ---- the game's Present: the id of the frame being presented.
    auto take_frame() -> std::uint32_t;

    // ---- presenter thread, per D3D12 Present. `inputs` null or generate
    // false presents the frame as is.
    void prepare(std::uint32_t id, const Inputs *inputs, bool generate);
    void present_start(std::uint32_t id);
    void present_end(std::uint32_t id);
    // Frame generation off until the next prepare().
    void pause();
} // namespace streamline_fg
