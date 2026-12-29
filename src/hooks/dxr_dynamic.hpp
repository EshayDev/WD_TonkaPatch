#pragma once

#include <d3d11.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <string_view>
#include <wrl/client.h>
#include "hooks/dxr_prop.hpp"
#include "hooks/dxr_extra_skin.hpp"

namespace dxr_lab {
    // Keep identities even for shaders that fail every caster classification.
    inline constexpr GUID atlas_shader_id {
        0x36dc46cc, 0x191a, 0x415b, {0x97, 0xfc, 0x09, 0x84, 0xde, 0x0e, 0x98, 0xb2}};
    struct AtlasShader {
        UINT words[4] {}, length {};
        bool operator==(const AtlasShader &) const = default;
    };
    inline void identifyAtlasShader(ID3D11DeviceChild *shader, std::string_view code) {
        if (code.size() < 20 || !code.starts_with("DXBC"))
            return;
        AtlasShader id {};
        id.length = static_cast<UINT>(code.size());
        for (UINT i = 0; i < 16; ++i)
            id.words[i / 4] = (id.words[i / 4] << 8) | static_cast<unsigned char>(code[4 + i]);
        shader->SetPrivateData(atlas_shader_id, sizeof(id), &id);
    }
    enum class DynamicKind : UINT { unknown, vehicle, pedestrian, prop };
    inline constexpr GUID dynamic_id {
        0x9700c20e, 0xa8be, 0x4703, {0x94, 0x35, 0xa1, 0xbe, 0xae, 0xd5, 0xe8, 0x9c}};

    // Slots vary even within a single material family. Retain them on the VS.
    struct DynamicVS {
        DynamicKind kind;
        UINT geometry, skinning, world;
        bool vehicleCaster {};
        UINT packedVariant {};
        UINT viewport {};
        bool pedestrianCaster {};
        bool objectCaster {};
        bool skinnedCaster {};
        UINT atlasId {};
        bool compound {};
    };

    inline bool pedestrian_atlas_variant(std::string_view code) {
        // DXBC IDs audited from camera subtraction through Z^8 and clip output.
        // Plain cloth shares the projection but is not necessarily a character.
        static constexpr char variants[][17] {
            // MaterialCharacter
            "\xb7\x96\xbf\x00\x32\xe4\x5c\x4f\x45\xdb\x2a\xb6\x65\x77\x4d\xed",
            "\x3c\x83\x56\x0e\xde\xb9\xf0\x9e\xee\x25\x7c\x07\x2a\xb6\x40\x8c",
            "\xd6\x57\x66\x96\x52\xba\xdc\xf1\x35\x46\x9b\xde\x14\xc0\x42\x03",
            "\xf6\x70\x9a\x4c\xa6\xde\x91\x35\x72\x97\xd1\x50\x36\xdd\xbc\x03",
            // MaterialDriverHair
            "\x5d\x36\x62\xd5\xaa\x1c\xaa\x89\x7e\xad\x9b\xb4\xcc\xef\x11\x3c",
            "\xdd\xc6\xc4\x54\x90\x7b\xde\x0d\x69\xce\x54\xd4\x5c\xbc\x46\x71",
            "\x74\x4a\xe6\x2b\x80\xd4\x28\x6d\xce\x10\x67\x3b\x04\x6b\x36\x07",
            "\x37\x48\x06\x0b\x34\x32\xad\x96\xf5\xd3\x11\xdf\x90\xe4\x8d\x91",
            // MaterialDriverCloth + CharacterMaterialModifier
            "\xeb\xcf\x46\x9d\xbd\x70\xca\xef\x2c\xbf\x21\x78\x76\x11\x4e\x58",
            "\x98\xf0\x0b\xbb\x5b\xd2\x85\x6d\xbd\xc3\xd1\x2e\xd3\x1a\x47\xae",
            "\xdc\xb6\xbd\x42\x2e\x07\x03\xcb\xf4\xae\x88\xf8\x7a\x97\x20\xf2",
            "\x36\x7f\x03\x6a\xbc\xd7\x55\x2f\xe3\x0b\x90\xd3\xa1\x9a\x32\x30",
            "\x6d\x21\xeb\x3d\x38\x55\x7d\x26\xa0\xf8\x9a\x4d\x03\xd2\x74\x5e",
            "\x82\x02\x5a\x83\x7e\xee\x54\xfc\xbf\x45\xd1\x65\x97\x42\x5b\xe0",
            "\x6e\xe0\xbb\xf8\x96\x68\x30\x51\x8f\x47\x5c\x53\xd6\x88\xce\xc8",
            "\x8f\xcd\xc9\x26\x44\xcf\xfb\xbd\xd6\x2c\x66\x10\xaa\x6e\x91\x19",
        };
        if (code.size() >= 20)
            for (const auto &id : variants)
                if (code.substr(4, 16) == std::string_view(id, 16))
                    return true;
        return false;
    }

    inline DynamicKind dynamic_material(ID3D11ShaderReflection *r) {
        auto has = [r](const char *name) {
            D3D11_SHADER_INPUT_BIND_DESC d {};
            return SUCCEEDED(r->GetResourceBindingDescByName(name, &d)) && d.Type == D3D_SIT_CBUFFER;
        };
        if (has("MaterialDriverCarPaint") || has("MaterialDriverCarGeneric") ||
            has("TireDeformationModifier") || has("LicensePlateModifier"))
            return DynamicKind::vehicle;
        if (has("MaterialCharacter") || has("CharacterMaterialModifier") ||
            has("MaterialDriverHair") || has("MaterialDriverEye") || has("MaterialDriverCloth"))
            return DynamicKind::pedestrian;
        if (has("MaterialNeonSign") || has("MaterialDriverWire"))
            return DynamicKind::prop;
        return DynamicKind::unknown;
    }

    inline void tag_dynamic_vs(const void *bytes, SIZE_T size, ID3D11ClassLinkage *, void **out) {
        if (!bytes || !out || !*out)
            return;
        const std::string_view code(static_cast<const char *>(bytes), size);
        identifyAtlasShader(static_cast<ID3D11VertexShader *>(*out), code);
        // Opaque compound batches: per-instance transform rows in v4..v7.
        // F23 discovery only. No object CB, and no evidence all are props.
        if (size == 4876 && code.starts_with("DXBC") &&
            code.substr(4, 16) == "\xa0\x6a\xf2\x04\x7c\x34\x3c\x88\x97\xec\x33\x4e\xa0\xd2\xf9\x5e") {
            DynamicVS tag {DynamicKind::unknown, 1, UINT_MAX, UINT_MAX};
            tag.compound = true;
            tag.atlasId = 0xa06af204;
            static_cast<ID3D11VertexShader *>(*out)->SetPrivateData(dynamic_id, sizeof(tag), &tag);
            return;
        }
        if (!code.contains("SceneGraphicObjectInstancePart") || !code.contains("_MeshDecompression"))
            return;
        Microsoft::WRL::ComPtr<ID3D11ShaderReflection> r;
        if (FAILED(D3DReflect(bytes, size, IID_PPV_ARGS(&r))))
            return;
        auto slot = [&](const char *buffer, const char *field, UINT offset, UINT length) -> UINT {
            D3D11_SHADER_INPUT_BIND_DESC d {};
            D3D11_SHADER_VARIABLE_DESC   v {};
            if (FAILED(r->GetResourceBindingDescByName(buffer, &d)) || d.Type != D3D_SIT_CBUFFER ||
                FAILED(r->GetConstantBufferByName(buffer)->GetVariableByName(field)->GetDesc(&v)) ||
                !(v.uFlags & D3D_SVF_USED) || v.StartOffset != offset || v.Size != length)
                return UINT_MAX;
            return d.BindPoint;
        };
        DynamicVS tag {dynamic_material(r.Get()),
                       slot("SceneGeometry", "_MeshDecompression", 32, 16),
                       slot("Skinning", "_BlendMatrices", 0, 255 * 48),
                       slot("SceneGraphicObjectInstancePart", "_WorldMatrix", 0, 48)};
        if (tag.geometry == UINT_MAX || tag.world == UINT_MAX)
            return;
        const bool extra = extraSkinCaster(bytes, size);
        if (tag.skinning == UINT_MAX && (code.contains("Skinning") ||
                                         (tag.kind == DynamicKind::pedestrian && !extra) ||
                                         tag.kind == DynamicKind::vehicle))
            return;
        // Only the facetted atlas projection has the reversible Z^8 encoding.
        // Opaque damaged bodywork can omit the paint material entirely.
        const bool damage = tag.kind == DynamicKind::unknown && tag.skinning != UINT_MAX &&
                            (slot("CollisionSpheresModifier", "_PlaneDamages", 32, 32) != UINT_MAX ||
                             slot("CollisionSpheresModifier", "_SpheresPosition", 256, 64) != UINT_MAX);
        // Material-free atlas permutations with signed BLENDWEIGHT0.xyz
        // positions and a single bone indexed by .w. Do not infer this from
        // Skinning alone: character shaders share the same constant buffers.
        if (tag.kind == DynamicKind::unknown && tag.geometry == 1 &&
            tag.skinning == 2 && tag.world == 3 && size >= 20) {
            constexpr std::string_view packed[] {
                "\x04\x5f\xb4\xce\xe7\x08\x8a\xf3\x8f\x9d\x74\x86\x0f\xf3\x98\xf2",
                "\xbe\x19\xa0\x55\xc1\x4c\x58\xd6\x41\x34\x90\x0e\x18\x40\xc7\xb1",
                "\xf5\xa8\xf8\xd4\x05\x44\xb5\x6f\x4f\x1c\xdc\xb7\xfd\x6f\x88\xda",
                "\xe8\x0a\x09\xc2\xcb\x16\xf0\xc5\xdc\x31\x0d\x37\x85\x44\x4b\x1f",
            };
            for (UINT i = 0; i < ARRAYSIZE(packed); ++i)
                if (code.substr(4, 16) == packed[i])
                    tag.packedVariant = i + 1;
        }
        tag.viewport = slot("Viewport", "_ViewRotProjectionMatrix", 0, 64);
        const bool atlas = tag.viewport != UINT_MAX &&
                           slot("Viewport", "_CameraPosition_MaxStaticReflectionMipIndex", 576, 16) == tag.viewport &&
                           slot("Viewport", "_UncompressDepthWeights_ShadowProjDepthMinValue", 736, 16) == tag.viewport &&
                           slot("Viewport", "_FacettedShadowCastParams", 880, 16) == tag.viewport &&
                           slot("Viewport", "_FSMClipPlanes", 896, 16) == tag.viewport;
        tag.vehicleCaster = (tag.kind == DynamicKind::vehicle || damage || tag.packedVariant) &&
                            tag.viewport == 0 && atlas;
        // Character cloth uses cb1; cb0 must retain the original wind constants.
        tag.pedestrianCaster = tag.kind == DynamicKind::pedestrian && atlas &&
                               pedestrian_atlas_variant(code);
        tag.objectCaster = atlas && tag.viewport == 0 && tag.world == 1 && tag.geometry == 2 &&
                           tag.skinning == UINT_MAX && propCaster(bytes, size);
        // Material-free, weighted shadow meshes observed in the street capture.
        // They can be animated props as well as people. Do not infer NPC identity.
        if (atlas && tag.viewport == 0 && tag.skinning != UINT_MAX &&
            tag.kind == DynamicKind::unknown && !tag.vehicleCaster) {
            constexpr char weighted[][17] {
                "\x16\xae\x14\x19\xc1\xd9\xc6\x05\x0e\xb0\xae\xae\x9d\xc3\x92\x99",
                "\x4f\xf8\x0a\xd6\x92\xd4\x7c\x6d\xa8\x80\x26\xd9\x38\x41\xbb\xf6",
                "\x38\x18\xca\x1d\x0e\x6d\xe4\x09\x7f\x55\x98\x90\x33\xa4\x90\x03",
                "\xe8\xbd\xfd\x73\xfc\xc3\x59\x3e\x70\x0b\x07\x56\xf0\xdf\x1c\x64",
            };
            for (const auto &id : weighted)
                if (code.substr(4, 16) == std::string_view(id, 16))
                    tag.skinnedCaster = true;
        }
        // Include the verified wind-driven cloth pair without a bone palette.
        if (extra && atlas && tag.viewport <= 1 && !tag.vehicleCaster && !tag.pedestrianCaster)
            tag.skinnedCaster = true;
        if (atlas && code.size() >= 8)
            for (unsigned i = 4; i < 8; ++i)
                tag.atlasId = (tag.atlasId << 8) | static_cast<unsigned char>(code[i]);
        static_cast<ID3D11VertexShader *>(*out)->SetPrivateData(dynamic_id, sizeof(tag), &tag);
    }

    inline void tag_dynamic_ps(const void *bytes, SIZE_T size, ID3D11ClassLinkage *, void **out) {
        if (!bytes || !out || !*out)
            return;
        const std::string_view code(static_cast<const char *>(bytes), size);
        identifyAtlasShader(static_cast<ID3D11PixelShader *>(*out), code);
        if (!code.contains("MaterialDriverCar") && !code.contains("MaterialCharacter") &&
            !code.contains("CharacterMaterialModifier") && !code.contains("MaterialDriverHair") &&
            !code.contains("MaterialDriverEye") && !code.contains("MaterialDriverCloth") &&
            !code.contains("MaterialNeonSign") && !code.contains("MaterialDriverWire"))
            return;
        Microsoft::WRL::ComPtr<ID3D11ShaderReflection> r;
        if (FAILED(D3DReflect(bytes, size, IID_PPV_ARGS(&r))))
            return;
        const auto kind = dynamic_material(r.Get());
        if (kind != DynamicKind::unknown)
            static_cast<ID3D11PixelShader *>(*out)->SetPrivateData(dynamic_id, sizeof(kind), &kind);
    }

    inline DynamicKind dynamic_kind(ID3D11DeviceContext *ctx) {
        Microsoft::WRL::ComPtr<ID3D11VertexShader> vs;
        ctx->VSGetShader(&vs, nullptr, nullptr);
        DynamicVS tag {};
        UINT      size = sizeof(tag);
        if (!vs || FAILED(vs->GetPrivateData(dynamic_id, &size, &tag)) || size != sizeof(tag))
            return DynamicKind::unknown;
        if (tag.kind != DynamicKind::unknown)
            return tag.kind;

        // Shared depth/geometry permutations aren't evidence of a particular object.
        Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
        ctx->PSGetShader(&ps, nullptr, nullptr);
        DynamicKind kind = DynamicKind::unknown;
        size = sizeof(kind);
        if (!ps || FAILED(ps->GetPrivateData(dynamic_id, &size, &kind)) || size != sizeof(kind))
            return DynamicKind::unknown;
        return tag.skinning != UINT_MAX || kind == DynamicKind::prop ? kind : DynamicKind::unknown;
    }
}
