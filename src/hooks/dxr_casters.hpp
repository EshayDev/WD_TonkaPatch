#pragma once

#include <bit>

#include "dxr_rigid0.h"
#include "dxr_rigid1.h"
#include "hooks/dxr_native.hpp"
#include "hooks/dxr_timing.hpp"

namespace dxr_lab {
    struct Batch {
        UINT indices, instances, first;
        INT  base;
        UINT start;
    };

    struct CasterFilter {
        using Buffer = ComPtr<ID3D11Buffer>;
        using SRV    = ComPtr<ID3D11ShaderResourceView>;
        ComPtr<ID3D11VertexShader> opaque, alpha;
        Buffer                     view;
        SRV                        table;
        static constexpr UINT capacity = 32768;
        void                  init(ID3D11Device *dev, const Scene &scene) {
            using Key = std::array<UINT, 4>;
            std::vector<Key> keys(capacity);
            UINT             placed = 0;
            for (const auto &instance : scene.instances) {
                if (instance.InstanceMask != 2)
                    continue;
                const auto &m    = instance.Transform;
                auto        pack = [](float v) {
                    return UINT(std::lround(std::clamp(v, -1.f, 1.f) * 32767)) & 65535;
                };
                Key k {std::bit_cast<UINT>(m[0][3]),
                       std::bit_cast<UINT>(m[1][3]),
                       std::bit_cast<UINT>(m[2][3]),
                       pack(m[1][0]) | (pack(m[0][0]) << 16)};
                if (!k[3])
                    continue;
                UINT hash = k[0] * 73856093u ^ k[1] * 19349663u ^ k[2] * 83492791u ^ k[3];
                hash ^= hash >> 16;
                for (UINT j = 0; j < 32; ++j) {
                    auto &entry = keys[(hash + j) & (capacity - 1)];
                    if (entry == k)
                        break;
                    if (!entry[3]) {
                        entry = k;
                        ++placed;
                        break;
                    }
                }
            }
            require(placed);
            Buffer                 lookup;
            CD3D11_BUFFER_DESC     d(capacity * sizeof(Key),
                                     D3D11_BIND_SHADER_RESOURCE,
                                     D3D11_USAGE_IMMUTABLE,
                                     0,
                                     D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
                                     sizeof(Key));
            D3D11_SUBRESOURCE_DATA data {keys.data(), 0, 0};
            check(dev->CreateBuffer(&d, &data, &lookup));
            check(dev->CreateShaderResourceView(lookup.Get(), nullptr, &table));
            d = CD3D11_BUFFER_DESC(16,
                                   D3D11_BIND_CONSTANT_BUFFER,
                                   D3D11_USAGE_DYNAMIC,
                                   D3D11_CPU_ACCESS_WRITE);
            check(dev->CreateBuffer(&d, nullptr, &view));
            check(dev->CreateVertexShader(dxr_rigid0, sizeof(dxr_rigid0), nullptr, &opaque));
            check(dev->CreateVertexShader(dxr_rigid1, sizeof(dxr_rigid1), nullptr, &alpha));
            log::get()->info("DXR lab: {} distinct building placements for shadow filtering",
                             placed);
        }
    };

    // Substitute only the verified rigid permutations on the game's facetted atlas.
    struct DirectCasters : CasterFilter {
        GpuTiming                    timing;
        bool                         armed = false, disabled = false;
        ComPtr<ID3D11DeviceContext1> context;
        ComPtr<ID3D11DepthStencilView> atlas;
        ComPtr<ID3D11SamplerState> passComparison;
        ULONGLONG nextAudit {};

        // Force only the selected comparison reads to return lit. The atlas,
        // long-range texture and subsequent blur draws remain untouched.
        template<class Draw>
        bool isolateProducer(ID3D11DeviceContext *ctx, const LightingSlots &slots, Draw draw) {
            const bool local = isolation == Isolation::atlasOnly || isolation == Isolation::bothMaps;
            const bool distant = isolation == Isolation::rangeOnly || isolation == Isolation::bothMaps;
            if (!vehicleKnockout || (!local && !distant))
                return false;
            constexpr UINT limit = D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT;
            ComPtr<ID3D11SamplerState> a, b;
            if (local && slots.atlasSampler < limit)
                ctx->PSGetSamplers(slots.atlasSampler, 1, &a);
            if (distant && slots.rangeSampler < limit)
                ctx->PSGetSamplers(slots.rangeSampler, 1, &b);
            if (!passComparison) {
                ComPtr<ID3D11Device> device;
                ctx->GetDevice(&device);
                CD3D11_SAMPLER_DESC desc(D3D11_DEFAULT);
                desc.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
                desc.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
                device->CreateSamplerState(&desc, &passComparison);
            }
            const bool valid = passComparison && (!local || a) && (!distant || b) &&
                               slots.atlasSampler != slots.rangeSampler;
            const auto now = GetTickCount64();
            if (now >= nextAudit) {
                nextAudit = now + 1000;
                D3D11_SAMPLER_DESC nearDesc {}, farDesc {};
                if (a) a->GetDesc(&nearDesc);
                if (b) b->GetDesc(&farDesc);
                log::get()->info("DXR lab: producer {} bytes atlas s{} range s{} {} applied={} comparisons={}/{}",
                                 slots.size, slots.atlasSampler, slots.rangeSampler,
                                 isolationNames[unsigned(isolation)], valid,
                                 UINT(nearDesc.ComparisonFunc), UINT(farDesc.ComparisonFunc));
            }
            if (!valid)
                return false;
            if (a)
                ctx->PSSetSamplers(slots.atlasSampler, 1, passComparison.GetAddressOf());
            if (b)
                ctx->PSSetSamplers(slots.rangeSampler, 1, passComparison.GetAddressOf());
            draw();
            if (a)
                ctx->PSSetSamplers(slots.atlasSampler, 1, a.GetAddressOf());
            if (b)
                ctx->PSSetSamplers(slots.rangeSampler, 1, b.GetAddressOf());
            return true;
        }
        UINT frames = 0, opaqueDraws = 0, alphaDraws = 0;
        ULONGLONG next = 0;

        void reset() {
            armed = false;
            atlas.Reset();
        }

        void prepare(ID3D11DeviceContext *ctx, UINT w, UINT h, const Constants &camera) {
            reset();
            if (disabled || !ctx || !active || active->width != w || active->height != h)
                return;
            // NativeSun dispatches through Context1, not necessarily the base interface address.
            ComPtr<ID3D11DeviceContext1> current;
            check(ctx->QueryInterface(IID_PPV_ARGS(&current)));
            if (active->context.Get() != current.Get() || (context && context != current))
                return;
            if (!context) {
                ComPtr<ID3D11Device> dev;
                ctx->GetDevice(&dev);
                init(dev.Get(), *active);
                context = current;
            }
            D3D11_MAPPED_SUBRESOURCE mapped {};
            check(ctx->Map(view.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
            std::memcpy(mapped.pData, camera.data(), 3 * sizeof(float));
            ctx->Unmap(view.Get(), 0);
            armed = true;
        }

        bool onAtlas(bool latch = true) {
            auto *ctx = context.Get();
            ComPtr<ID3D11DepthStencilView> depthView;
            ID3D11RenderTargetView *targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] {};
            ctx->OMGetRenderTargets(UINT(std::size(targets)), targets, &depthView);
            bool color = false;
            for (auto *target : targets) {
                if (target) {
                    target->Release();
                    color = true;
                }
            }
            if (color || !depthView || (atlas && depthView != atlas))
                return false;
            if (!atlas) {
                D3D11_DEPTH_STENCIL_VIEW_DESC ds {};
                depthView->GetDesc(&ds);
                if (ds.Format != DXGI_FORMAT_D32_FLOAT ||
                    ds.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D || ds.Flags)
                    return false;
                ComPtr<ID3D11Resource> res;
                ComPtr<ID3D11Texture2D> tex;
                depthView->GetResource(&res);
                if (FAILED(res.As(&tex)))
                    return false;
                D3D11_TEXTURE2D_DESC d {};
                tex->GetDesc(&d);
                if (d.Format != DXGI_FORMAT_R32_TYPELESS || d.Width != 8192 || d.Height != 8192 ||
                    d.SampleDesc.Count != 1 || d.ArraySize != 1 || d.MipLevels != 1)
                    return false;
                if (!latch)
                    return true;
                atlas = depthView;
                timing.mark(ctx, 0);
            }

            return true;
        }

        template<class Draw>
        bool depth(Batch b, Draw original) {
            if (!armed || disabled || !b.indices || !b.instances)
                return false;
            auto *ctx = context.Get();
            ComPtr<ID3D11VertexShader> vs;
            ctx->VSGetShader(&vs, nullptr, nullptr);
            CasterKind tag = CasterKind::none;
            UINT bytes = sizeof(tag);
            if (!vs || FAILED(vs->GetPrivateData(caster_id, &bytes, &tag)) ||
                bytes != sizeof(tag) || (tag != CasterKind::opaque && tag != CasterKind::alpha))
                return false;

            ComPtr<ID3D11InputLayout> ia;
            ctx->IAGetInputLayout(&ia);
            UINT slot = 0;
            bytes = sizeof(slot);
            if (!ia || FAILED(ia->GetPrivateData(caster_id, &bytes, &slot)) ||
                bytes != sizeof(slot) || slot >= D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT || !onAtlas())
                return false;

            Buffer cb;
            SRV saved;
            UINT start = 0, count = 0;
            ctx->VSGetConstantBuffers1(13, 1, &cb, &start, &count);
            ctx->VSGetShaderResources(15, 1, &saved);
            ctx->VSSetConstantBuffers(13, 1, view.GetAddressOf());
            ctx->VSSetShaderResources(15, 1, table.GetAddressOf());
            ctx->VSSetShader(tag == CasterKind::opaque ? opaque.Get() : alpha.Get(), nullptr, 0);
            auto restore = [&] {
                ctx->VSSetShader(vs.Get(), nullptr, 0);
                ctx->VSSetShaderResources(15, 1, saved.GetAddressOf());
                ctx->VSSetConstantBuffers1(13, 1, cb.GetAddressOf(), &start, &count);
            };
            try {
                original();
            } catch (...) {
                restore();
                throw;
            }
            restore();
            ++(tag == CasterKind::opaque ? opaqueDraws : alphaDraws);
            return true;
        }

        void report_frame() {
            if (!armed)
                return;
            ++frames;
            const auto now = GetTickCount64();
            if (now < next)
                return;
            log::get()->info("DXR lab: direct caster filtering, {} frames, {} opaque and {} alpha draws",
                             frames, opaqueDraws, alphaDraws);
            frames = opaqueDraws = alphaDraws = 0;
            next = now + 5000;
        }
    };
} // namespace dxr_lab
