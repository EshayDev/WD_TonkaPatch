#pragma once
#include "hooks/dxr_dynamic.hpp"
#include "hooks/dxr_hair.hpp"
#include <d3d11_1.h>

namespace dxr_lab {
    // Only these pairs have matching UV semantics, material channel and cutoff.
    // Unsupported hair (including dither permutations) stays in the native atlas.
    struct HairBindings {
        template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
        Ptr<ID3D11ShaderResourceView> texture, oldTexture;
        Ptr<ID3D11SamplerState> sampler, oldSampler;
        Ptr<ID3D11Buffer> material, oldMaterial;
        UINT first {}, count {}, oldFirst {}, oldCount {};
        ID3D11DeviceContext1 *bound {};

        static bool matches(ID3D11DeviceChild *shader, const AtlasShader &expected) {
            AtlasShader id {};
            UINT size = sizeof(id);
            return shader && SUCCEEDED(shader->GetPrivateData(atlas_shader_id, &size, &id)) &&
                   size == sizeof(id) && id == expected;
        }

        bool prepare(ID3D11DeviceContext1 *ctx, ID3D11VertexShader *vs, ID3D11PixelShader *ps,
                     bool blue) {
            constexpr AtlasShader vertex[] {
                {{0x5d3662d5,0xaa1caa89,0x7ead9bb4,0xccef113c},8392},
                {{0xddc6c454,0x907bde0d,0x69ce54d4,0x5cbc4671},8396}
            };
            constexpr AtlasShader pixel[] {
                {{0x7d648682,0xa856f757,0x7b8defbe,0x95609e8e},3488},
                {{0x3a89876f,0xa011a6f0,0x9a27ff7f,0xaa297266},3500}
            };
            if (!matches(vs, vertex[blue]) || !matches(ps, pixel[blue]))
                return false;
            ctx->PSGetShaderResources(0, 1, &texture);
            ctx->PSGetSamplers(0, 1, &sampler);
            ctx->PSGetConstantBuffers1(0, 1, &material, &first, &count);
            if (!texture || !sampler || !material || count < 19)
                return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC view {};
            D3D11_BUFFER_DESC desc {};
            texture->GetDesc(&view);
            material->GetDesc(&desc);
            return view.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D &&
                   (UINT64(first) + 19) * 16 <= desc.ByteWidth;
        }

        void bind(ID3D11DeviceContext1 *ctx) {
            ctx->GSGetShaderResources(0, 1, &oldTexture);
            ctx->GSGetSamplers(0, 1, &oldSampler);
            ctx->GSGetConstantBuffers1(0, 1, &oldMaterial, &oldFirst, &oldCount);
            bound = ctx;
            ctx->GSSetShaderResources(0, 1, texture.GetAddressOf());
            ctx->GSSetSamplers(0, 1, sampler.GetAddressOf());
            ctx->GSSetConstantBuffers1(0, 1, material.GetAddressOf(), &first, &count);
        }
        ~HairBindings() {
            if (!bound)
                return;
            bound->GSSetShaderResources(0, 1, oldTexture.GetAddressOf());
            bound->GSSetSamplers(0, 1, oldSampler.GetAddressOf());
            if (oldMaterial)
                bound->GSSetConstantBuffers1(0, 1, oldMaterial.GetAddressOf(), &oldFirst, &oldCount);
            else
                bound->GSSetConstantBuffers(0, 1, oldMaterial.GetAddressOf());
        }
    };
} // namespace dxr_lab
