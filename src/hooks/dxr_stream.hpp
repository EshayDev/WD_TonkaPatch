#pragma once

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "hooks/dxr_dynamic.hpp"

namespace dxr_lab {
    // A pass-through stream-output shader uses the exact VS output signature.
    // Collect positions *after* the engine applies skinning, damage and instancing.
    inline constexpr GUID stream_id {
        0x5dbd1024, 0x7931, 0x42cb, {0x86, 0x4c, 0x79, 0x6d, 0x57, 0x10, 0xe1, 0xd0}};

    inline void tag_stream(const void *bytes, SIZE_T size, ID3D11ClassLinkage *link, void **out) {
        if (!bytes || !out || !*out || link)
            return;
        auto     *vs = static_cast<ID3D11VertexShader *>(*out);
        DynamicVS tag {};
        UINT      length = sizeof(tag);
        if (FAILED(vs->GetPrivateData(dynamic_id, &length, &tag)) || length != sizeof(tag))
            return;
        Microsoft::WRL::ComPtr<ID3D11ShaderReflection> reflection;
        if (FAILED(D3DReflect(bytes, size, IID_PPV_ARGS(&reflection))))
            return;
        D3D11_SHADER_DESC desc {};
        if (FAILED(reflection->GetDesc(&desc)))
            return;
        for (UINT i = 0; i < desc.OutputParameters; ++i) {
            D3D11_SIGNATURE_PARAMETER_DESC p {};
            if (FAILED(reflection->GetOutputParameterDesc(i, &p)) ||
                p.SystemValueType != D3D_NAME_POSITION || p.Mask != 15)
                continue;
            Microsoft::WRL::ComPtr<ID3D11Device> dev;
            vs->GetDevice(&dev);
            const D3D11_SO_DECLARATION_ENTRY entry {0, p.SemanticName, p.SemanticIndex, 0, 4, 0};
            const UINT                       stride = 16;
            Microsoft::WRL::ComPtr<ID3D11GeometryShader> stream;
            if (SUCCEEDED(dev->CreateGeometryShaderWithStreamOutput(bytes,
                                                                    size,
                                                                    &entry,
                                                                    1,
                                                                    &stride,
                                                                    1,
                                                                    D3D11_SO_NO_RASTERIZED_STREAM,
                                                                    nullptr,
                                                                    &stream)))
                vs->SetPrivateDataInterface(stream_id, stream.Get());
            return;
        }
    }
} // namespace dxr_lab
