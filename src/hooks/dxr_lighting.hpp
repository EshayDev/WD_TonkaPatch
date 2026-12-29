#pragma once

#include <d3d11.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <string_view>
#include <wrl/client.h>

#include "logger.hpp"

namespace dxr_lab {
    // Tag the shader object, not its address: the driver can recycle addresses.
    inline constexpr GUID lighting_id {
        0x894fec65, 0x64b3, 0x46b1, {0xb2, 0x73, 0x16, 0x5f, 0x94, 0x88, 0xa9, 0x83}};
    inline constexpr GUID caster_id {
        0x621108bd, 0xa912, 0x4821, {0xba, 0x12, 0xf5, 0x45, 0x96, 0x11, 0xec, 0x75}};
    enum class CasterKind : UINT { none, compact, opaque, alpha };

    inline void
        layout(const D3D11_INPUT_ELEMENT_DESC *elements, UINT n, const void *, SIZE_T, void **out) {
        if (!out || !*out || !elements)
            return;
        UINT slot = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
        bool xyz = false, rotation = false;
        UINT next = 0;
        for (UINT i = 0; i < n; ++i) {
            const auto &e = elements[i];
            if (e.InputSlotClass != D3D11_INPUT_PER_INSTANCE_DATA)
                continue;
            if (e.InstanceDataStepRate != 1 ||
                (slot != D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT && slot != e.InputSlot))
                return;
            slot = e.InputSlot;
            const UINT offset =
                e.AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT ? next : e.AlignedByteOffset;
            next = UINT_MAX;
            if (_stricmp(e.SemanticName, "TEXCOORD") != 0)
                continue;
            if (e.SemanticIndex == 4 && e.Format == DXGI_FORMAT_R32G32B32_FLOAT && offset == 0) {
                xyz  = true;
                next = 12;
            }
            if (e.SemanticIndex == 5 &&
                (e.Format == DXGI_FORMAT_R16G16_SNORM ||
                 e.Format == DXGI_FORMAT_R16G16B16A16_SNORM) &&
                offset == 12)
                rotation = true;
        }
        if (xyz && rotation)
            static_cast<ID3D11InputLayout *>(*out)->SetPrivateData(caster_id, sizeof(slot), &slot);
    }

    inline void caster(const void *bytes, SIZE_T size, ID3D11ClassLinkage *, void **out) {
        if (!out || !*out || !bytes)
            return;
        const std::string_view code(static_cast<const char *>(bytes), size);
        if (!code.contains("_FacettedShadowCastParams") || !code.contains("_MeshDecompression"))
            return;
        Microsoft::WRL::ComPtr<ID3D11ShaderReflection> r;
        if (FAILED(D3DReflect(bytes, size, IID_PPV_ARGS(&r))))
            return;
        D3D11_SHADER_DESC d {};
        if (FAILED(r->GetDesc(&d)))
            return;
        for (UINT i = 0; i < d.ConstantBuffers; ++i) {
            D3D11_SHADER_BUFFER_DESC b {};
            if (FAILED(r->GetConstantBufferByIndex(i)->GetDesc(&b)))
                return;
            const std::string_view name(b.Name);
            if (name != "Viewport" && name != "SceneGeometry" && name != "MaterialDriverBuilding" &&
                name != "MaterialDriverGeneric")
                return;
        }
        auto used = [&](const char *name) {
            D3D11_SHADER_VARIABLE_DESC v {};
            return SUCCEEDED(r->GetConstantBufferByName("Viewport")
                                 ->GetVariableByName(name)
                                 ->GetDesc(&v)) &&
                   (v.uFlags & D3D_SVF_USED);
        };
        if (!used("_FacettedShadowCastParams") || !used("_FSMClipPlanes"))
            return;
        bool xyz = false, rotation = false;
        for (UINT i = 0; i < d.InputParameters; ++i) {
            D3D11_SIGNATURE_PARAMETER_DESC p {};
            if (FAILED(r->GetInputParameterDesc(i, &p)) ||
                _stricmp(p.SemanticName, "TEXCOORD") != 0)
                continue;
            if (p.SemanticIndex == 4 && p.ReadWriteMask == 7)
                xyz = true;
            if (p.SemanticIndex == 5 && p.ReadWriteMask == 3)
                rotation = true;
        }
        if (xyz && rotation) {
            // Only substitute shaders whose full DXBC identity we verified.
            constexpr unsigned char opaque[] {0xdb,
                                              0x88,
                                              0x85,
                                              0xb2,
                                              0x76,
                                              0xae,
                                              0x4d,
                                              0x98,
                                              0x0d,
                                              0x8a,
                                              0x15,
                                              0xf1,
                                              0x49,
                                              0xab,
                                              0xec,
                                              0x56};
            constexpr unsigned char alpha[] {0x3e,
                                             0x87,
                                             0xfb,
                                             0x51,
                                             0xa7,
                                             0x5f,
                                             0xf1,
                                             0x9d,
                                             0x04,
                                             0xaa,
                                             0xab,
                                             0x3f,
                                             0x6a,
                                             0x2b,
                                             0x8c,
                                             0x4f};
            CasterKind              tag = CasterKind::compact;
            if (size == 5024 && !std::memcmp(code.data() + 4, opaque, 16))
                tag = CasterKind::opaque;
            if (size == 7952 && !std::memcmp(code.data() + 4, alpha, 16))
                tag = CasterKind::alpha;
            static_cast<ID3D11VertexShader *>(*out)->SetPrivateData(caster_id, sizeof(tag), &tag);
            log::get()->info("DXR lab: rigid shadow VS {} bytes ({})",
                             size,
                             tag == CasterKind::compact ? "native passthrough" : "vertex filter");
        }
    }

    enum class SunPath : UINT { other, inlineShadow, probeAlpha, producer, blur };
    struct LightingSlots {
        UINT    probe, depth, screen, size;
        SunPath path;
        UINT atlasSampler = UINT_MAX, rangeSampler = UINT_MAX;
    };

    inline void identify(const void *bytes, SIZE_T size, ID3D11ClassLinkage *, void **out) {
        if (!out || !*out || !bytes)
            return;
        const std::string_view code(static_cast<const char *>(bytes), size);
        const bool             blur     = code.contains("ShadowMaskBlur__ShadowMaskTexture");
        const bool             producer = code.contains("LightProbesGlobal") &&
                                          code.contains("LightData__LightShadowTexture");
        if (!blur && !producer && !code.contains("DeferredLightingBase__ProbeLightingTexture"))
            return;
        Microsoft::WRL::ComPtr<ID3D11ShaderReflection> reflection;
        if (FAILED(D3DReflect(bytes, size, IID_PPV_ARGS(&reflection))))
            return;
        D3D11_SHADER_DESC desc {};
        if (FAILED(reflection->GetDesc(&desc)))
            return;
        auto texture = [&](std::string_view prefix) -> UINT {
            for (UINT i = 0; i < desc.BoundResources; ++i) {
                D3D11_SHADER_INPUT_BIND_DESC r {};
                if (SUCCEEDED(reflection->GetResourceBindingDesc(i, &r)) &&
                    r.Type == D3D_SIT_TEXTURE && r.BindCount == 1 &&
                    std::string_view(r.Name).starts_with(prefix))
                    return r.BindPoint;
            }
            return D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
        };
        auto field = [&](const char *buffer, UINT slot, const char *name, UINT offset) {
            D3D11_SHADER_INPUT_BIND_DESC r {};
            D3D11_SHADER_VARIABLE_DESC   v {};
            return SUCCEEDED(reflection->GetResourceBindingDescByName(buffer, &r)) &&
                   r.Type == D3D_SIT_CBUFFER && r.BindPoint == slot &&
                   SUCCEEDED(reflection->GetConstantBufferByName(buffer)
                                 ->GetVariableByName(name)
                                 ->GetDesc(&v)) &&
                   (v.uFlags & D3D_SVF_USED) && v.StartOffset == offset;
        };
        // Procedural shadows and reflections can insert additional buffers
        // between LightData and DeferredLightingCommon.
        D3D11_SHADER_INPUT_BIND_DESC screen {};
        LightingSlots                slots {texture("DeferredLightingBase__ProbeLightingTexture"),
                                            texture("DeferredLightingCommon__DepthSampler"),
                                            0,
                                            static_cast<UINT>(size),
                                            SunPath::other};
        constexpr UINT               limit = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
        if (SUCCEEDED(reflection->GetResourceBindingDescByName("DeferredLightingCommon", &screen)))
            slots.screen = screen.BindPoint;
        if (blur || (producer && desc.OutputParameters == 2)) {
            slots.probe = texture(blur ? "ShadowMaskBlur__ShadowMaskTexture"
                                       : "LightData__LightShadowTexture");
            if (slots.probe >= limit)
                return;
            slots.path = blur ? SunPath::blur : SunPath::producer;
            if (producer && !blur) {
                auto comparison = [&](const char *name) -> UINT {
                    D3D11_SHADER_INPUT_BIND_DESC d {};
                    if (FAILED(reflection->GetResourceBindingDescByName(name, &d)) ||
                        d.Type != D3D_SIT_SAMPLER || d.BindCount != 1 ||
                        !(d.uFlags & D3D_SIF_COMPARISON_SAMPLER))
                        return UINT_MAX;
                    return d.BindPoint;
                };
                slots.atlasSampler = comparison("ShadowRealSampler");
                slots.rangeSampler = comparison("LongRangeShadowSampler");
            }
        } else if (slots.probe < limit && slots.depth < limit && slots.screen >= 3 &&
                   slots.screen < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT &&
                   field("Viewport", 1, "_InvProjectionMatrix", 192) &&
                   field("Viewport", 1, "_InvViewMatrix", 432) &&
                   field("Viewport", 1, "_CameraPosition_MaxStaticReflectionMipIndex", 576) &&
                   field("LightData", 2, "_LightShadowFactor", 464) &&
                   field("LightData", 2, "_LightDirection", 704) &&
                   field("DeferredLightingCommon", slots.screen, "_UVToViewSpace", 32) &&
                   field("DeferredLightingCommon", slots.screen, "_VPosOffset", 48) &&
                   field("DeferredLightingCommon", slots.screen, "_VPosScale", 64)) {
            // Inline CSM variants read probe RGB only. Changing alpha there
            // would report a successful dispatch without affecting sunlight.
            slots.path = texture("LightData__LongRangeShadowVolumeTexture") < limit
                             ? SunPath::inlineShadow
                             : SunPath::probeAlpha;
        }
        static_cast<ID3D11PixelShader *>(*out)->SetPrivateData(lighting_id, sizeof(slots), &slots);
    }
} // namespace dxr_lab
