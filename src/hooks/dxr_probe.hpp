#pragma once
#include "hooks/dxr_casters.hpp"
#include "hooks/dxr_stream.hpp"

namespace dxr_lab {
    // Sample one frame every five seconds. Keep the native draw and native
    // shadows intact until live post-skinning positions can be verified.
    struct GeometryProbe {
        static constexpr UINT limit = 65535;
        struct Sample {
            ComPtr<ID3D11Buffer>   output, read;
            ComPtr<ID3D11Resource> depth;
            UINT                   draws {}, count {}, instances {};
        };
        std::array<Sample, 4>   samples {};
        ComPtr<ID3D11Texture2D> zRead;
        UINT                    width {}, height {};
        ULONGLONG               next {};
        bool                    recording {}, pending {}, disabled {};

        void begin(ID3D11DeviceContext *ctx, UINT w, UINT h) {
            recording = false;
            if (disabled)
                return;
            if (pending)
                resolve(ctx);
            if (pending || GetTickCount64() < next)
                return;
            width  = w;
            height = h;
            for (auto &s : samples) {
                s.draws = s.count = s.instances = 0;
                s.depth.Reset();
            }
            next      = GetTickCount64() + 5000;
            recording = true;
        }

        template<class Draw>
        void observe(ID3D11DeviceContext *ctx, Batch batch, Draw original) {
            if (!recording || !batch.instances || !batch.indices || batch.indices % 3)
                return;
            auto kind = dynamic_kind(ctx);
            if (kind == DynamicKind::unknown)
                return;
            auto                    &s = samples[UINT(kind)];
            D3D11_PRIMITIVE_TOPOLOGY topology {};
            ctx->IAGetPrimitiveTopology(&topology);
            if (topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST)
                return;
            D3D11_VIEWPORT vp {};
            UINT           n = 1;
            ctx->RSGetViewports(&n, &vp);
            if (n != 1 || vp.Width != width || vp.Height != height || vp.TopLeftX || vp.TopLeftY ||
                vp.MinDepth != 0 || vp.MaxDepth != 1)
                return;
            ComPtr<ID3D11DepthStencilView> ds;
            ComPtr<ID3D11RenderTargetView> rt;
            ctx->OMGetRenderTargets(1, &rt, &ds);
            if (!ds || !rt)
                return;
            ++s.draws;
            if (kind == DynamicKind::vehicle && enableVehicles)
                return;
            if (s.count || batch.indices > limit / batch.instances)
                return;
            ComPtr<ID3D11GeometryShader> gs;
            ctx->GSGetShader(&gs, nullptr, nullptr);
            if (gs)
                return;
            ID3D11Buffer *old[4] {};
            ctx->SOGetTargets(4, old);
            bool busy = false;
            for (auto *b : old)
                if (b) {
                    b->Release();
                    busy = true;
                }
            if (busy)
                return;
            ComPtr<ID3D11VertexShader> vs;
            ctx->VSGetShader(&vs, nullptr, nullptr);
            UINT bytes = sizeof(ID3D11GeometryShader *);
            if (!vs || FAILED(vs->GetPrivateData(stream_id, &bytes, gs.GetAddressOf())) || !gs)
                return;
            if (!s.output) {
                ComPtr<ID3D11Device> dev;
                ctx->GetDevice(&dev);
                CD3D11_BUFFER_DESC d(limit * 16, D3D11_BIND_STREAM_OUTPUT);
                check(dev->CreateBuffer(&d, nullptr, &s.output));
                d.Usage          = D3D11_USAGE_STAGING;
                d.BindFlags      = 0;
                d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                check(dev->CreateBuffer(&d, nullptr, &s.read));
            }
            ds->GetResource(&s.depth);
            UINT offset = 0;
            ctx->SOSetTargets(1, s.output.GetAddressOf(), &offset);
            ctx->GSSetShader(gs.Get(), nullptr, 0);
            original(); // NO_RASTERIZED_STREAM: no color, depth or pixel shader work.
            ctx->GSSetShader(nullptr, nullptr, 0);
            ctx->SOSetTargets(0, nullptr, nullptr);
            s.instances = batch.instances;
            s.count     = batch.indices * batch.instances;
        }

        void submit(ID3D11DeviceContext *ctx, ID3D11ShaderResourceView *depth, ID3D11Texture2D *z) {
            if (!recording)
                return;
            recording = false;
            ComPtr<ID3D11Resource> source;
            depth->GetResource(&source);
            for (auto &s : samples) {
                if (s.depth != source)
                    s.count = 0;
                s.depth.Reset();
                if (!s.count)
                    continue;
                D3D11_BOX box {0, 0, 0, s.count * 16, 1, 1};
                ctx->CopySubresourceRegion(s.read.Get(), 0, 0, 0, 0, s.output.Get(), 0, &box);
            }
            log::get()->info(
                "DXR lab: geometry candidates vehicle {}, character {}, prop {} draws; "
                "main-depth stream vertices {}/{}/{}",
                samples[1].draws,
                samples[2].draws,
                samples[3].draws,
                samples[1].count,
                samples[2].count,
                samples[3].count);
            if (!samples[1].count && !samples[2].count && !samples[3].count)
                return;
            if (!zRead) {
                ComPtr<ID3D11Device> dev;
                ctx->GetDevice(&dev);
                CD3D11_TEXTURE2D_DESC d(DXGI_FORMAT_R32_FLOAT,
                                        width,
                                        height,
                                        1,
                                        1,
                                        0,
                                        D3D11_USAGE_STAGING,
                                        D3D11_CPU_ACCESS_READ);
                check(dev->CreateTexture2D(&d, nullptr, &zRead));
            }
            ctx->CopyResource(zRead.Get(), z);
            pending = true;
        }

        void resolve(ID3D11DeviceContext *ctx) {
            D3D11_MAPPED_SUBRESOURCE z {};
            if (FAILED(ctx->Map(zRead.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &z)))
                return;
            constexpr const char *names[] {"unknown", "vehicle", "character", "prop"};
            for (UINT i = 1; i < samples.size(); ++i) {
                auto                    &s = samples[i];
                D3D11_MAPPED_SUBRESOURCE vertices {};
                if (!s.count || FAILED(ctx->Map(s.read.Get(),
                                                0,
                                                D3D11_MAP_READ,
                                                D3D11_MAP_FLAG_DO_NOT_WAIT,
                                                &vertices)))
                    continue;
                UINT        visible = 0, aligned = 0;
                const auto *pos = static_cast<const float *>(vertices.pData);
                for (UINT j = 0; j < s.count; j += 1 + s.count / 2048) {
                    const float *v = pos + j * 4;
                    if (!(v[3] > .1f && v[3] < 150.f))
                        continue;
                    float x = (.5f + .5f * v[0] / v[3]) * width,
                          y = (.5f - .5f * v[1] / v[3]) * height;
                    if (!(x >= 0 && x < width && y >= 0 && y < height))
                        continue;
                    auto  row = static_cast<const unsigned char *>(z.pData) + UINT(y) * z.RowPitch;
                    float depth = reinterpret_cast<const float *>(row)[UINT(x)];
                    ++visible;
                    aligned += std::abs(depth - v[2] / v[3]) < .025f / (v[3] * v[3]) + 2e-6f;
                }
                ctx->Unmap(s.read.Get(), 0);
                log::get()->info("DXR lab: {} stream {} triangles, {} instances, "
                                 "{}/{} on-screen samples near scene depth",
                                 names[i],
                                 s.count / 3,
                                 s.instances,
                                 aligned,
                                 visible);
            }
            ctx->Unmap(zRead.Get(), 0);
            pending = false;
        }
    };
} // namespace dxr_lab
