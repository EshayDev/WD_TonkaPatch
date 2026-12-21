#pragma once

struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

namespace fsr_sr {
    struct Inputs {
        ID3D11Texture2D *color, *depth, *motion, *output;
        float            jitter_x, jitter_y;
        bool             reset, inverted;
        bool             hdr       = true;
        const float     *view_proj = nullptr; // Unjittered, row-major clip = M * world.
    };

    // Borrowed for one dispatch. Leave inputs in NON_PIXEL_SHADER_RESOURCE and output in UAV.
    struct Frame {
        ID3D12Device              *device;
        ID3D12GraphicsCommandList *list;
        ID3D12Resource            *color, *depth, *motion, *output;
        unsigned                   width, height, output_width, output_height;
        float                      jitter_x, jitter_y;
        bool                       reset, inverted;
        bool                       hdr = true;
    };

    using Record = bool (*)(const Frame &);
    // Create only the bridge and provider context. No textures or GPU work yet.
    void warmup(ID3D11DeviceContext *context, Frame sizes, Record init);
    // Immediate context only. A null callback selects FidelityFX Super Resolution.
    auto evaluate(ID3D11DeviceContext *context, const Inputs &inputs, Record record = nullptr)
        -> bool;
    void shutdown();
} // namespace fsr_sr
