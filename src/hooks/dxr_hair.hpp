#pragma once

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

namespace dxr_lab {
    // Mirror the non-dithered hair PS bindings at GS t0/s0/b0 during capture.
    inline HRESULT createHairGS(ID3D11Device *device, bool blue, ID3D11GeometryShader **out) {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (!device)
            return E_INVALIDARG;

        static constexpr char source[] = R"(
Texture2D<float4> mask : register(t0);
SamplerState original : register(s0);
cbuffer Material : register(b0) { float threshold : packoffset(c18.w); };
struct Vertex { float4 pos : SV_Position; float2 uv : UV_NAME; };
struct Output { float4 pos : SV_Position; };

Vertex midpoint(Vertex a, Vertex b) {
    Vertex m;
    m.uv = (a.uv + b.uv) * .5;
    m.pos = (a.pos + b.pos) * .5;
    // Average linear depth, then restore the atlas VS's eighth-power encoding.
    float z = (sqrt(sqrt(sqrt(a.pos.z))) + sqrt(sqrt(sqrt(b.pos.z)))) * .5;
    z *= z;
    z *= z;
    m.pos.z = z * z;
    return m;
}

void emitFace(Vertex a, Vertex b, Vertex c, inout TriangleStream<Output> stream) {
    float2 uv = (a.uv + b.uv + c.uv) / 3;
    bool reject = mask.SampleLevel(original, uv, 0).CHANNEL < threshold;
    Output v;
    v.pos = a.pos;
    stream.Append(v);
    v.pos = reject ? a.pos : b.pos;
    stream.Append(v);
    v.pos = reject ? a.pos : c.pos;
    stream.Append(v);
    stream.RestartStrip();
}

[maxvertexcount(12)]
void main(triangle Vertex v[3], inout TriangleStream<Output> stream) {
    Vertex ab = midpoint(v[0], v[1]);
    Vertex bc = midpoint(v[1], v[2]);
    Vertex ca = midpoint(v[2], v[0]);
    emitFace(v[0], ab, ca, stream);
    emitFace(v[1], bc, ab, stream);
    emitFace(v[2], ca, bc, stream);
    emitFace(ab, bc, ca, stream);
}
)";
        struct Bytecode {
            Microsoft::WRL::ComPtr<ID3DBlob> blob;
            HRESULT result;

            explicit Bytecode(bool specular) {
                const D3D_SHADER_MACRO macros[] = {{"UV_NAME", specular ? "specularUV" : "alphaUV"},
                                                   {"CHANNEL", specular ? "b" : "g"},
                                                   {nullptr, nullptr}};
                result = D3DCompile(source, sizeof(source) - 1, "dxr_hair", macros, nullptr, "main",
                                    "gs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, nullptr);
            }
        };
        static const Bytecode variants[] = {Bytecode(false), Bytecode(true)};
        const auto &code = variants[blue];
        if (FAILED(code.result))
            return code.result;
        const D3D11_SO_DECLARATION_ENTRY entry {0, "SV_Position", 0, 0, 4, 0};
        const UINT stride = 16;
        return device->CreateGeometryShaderWithStreamOutput(
            code.blob->GetBufferPointer(), code.blob->GetBufferSize(), &entry, 1, &stride, 1,
            D3D11_SO_NO_RASTERIZED_STREAM, nullptr, out);
    }
} // namespace dxr_lab
