#pragma once
#include <d3d11_1.h>

#include "dxr_view.h"
#include "dxr_pack.h"
#include "dxr_dedup.h"
#include "hooks/dxr_lab.hpp"
#include "hooks/dxr_lighting.hpp"

namespace dxr_lab {
    struct VehicleBatches {
        std::array<UINT, 512> sizes {};
        UINT count {};
        ComPtr<ID3D11ShaderResourceView> raw;
    };

    struct NativeSun {
        ComPtr<ID3D11ComputeShader> uniquePack;
        ComPtr<ID3D11Buffer> candidates;
        UINT uniqueDispatches {}, regularDispatches {};
        bool usedDedup {};
        ULONGLONG nextDedupReport {};

        UINT prepareCandidates(ID3D11DeviceContext *ctx, const VehicleBatches *batches, UINT vertices) {
            if (!deduplicate || !uniquePack || !candidates || !batches || !batches->raw ||
                batches->count < 2 || batches->count > batches->sizes.size())
                return 0;
            using Row = std::array<UINT, 4>;
            static_assert(VehicleAS::maxVertices / 768 + 512 <= 3584);
            D3D11_MAPPED_SUBRESOURCE mapped {};
            if (FAILED(ctx->Map(candidates.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
                return 0;
            auto *rows = static_cast<Row *>(mapped.pData);
            UINT first = 0, groups = 0;
            bool repeated = false;
            for (UINT i = 0; i < batches->count; ++i) {
                const UINT size = batches->sizes[i];
                if (!size || size % 3 || size > vertices - first) {
                    ctx->Unmap(candidates.Get(), 0);
                    return 0;
                }
                UINT previous = i;
                while (previous && batches->sizes[previous - 1] != size)
                    --previous;
                repeated |= previous != 0;
                rows[i] = {first, first + size, previous, 0};
                for (UINT offset = 0; offset < size; offset += 768)
                    rows[512 + groups++] = {first + offset, i, 0, 0};
                first += size;
            }
            ctx->Unmap(candidates.Get(), 0);
            return repeated && first == vertices ? groups : 0;
        }

        ComPtr<ID3D11ComputeShader>       prepare, pack;
        ComPtr<ID3D11Texture2D>           probe, depth, params;
        ComPtr<ID3D11ShaderResourceView>  lighting;
        ComPtr<ID3D11UnorderedAccessView> depthOut, paramsOut;
        ComPtr<ID3D11Texture2D>           telemetry, comparison;
        static constexpr UINT             rows    = 12;
        bool                              pending = false;
        ULONGLONG                         next    = 0;
        ULONGLONG                         validUntil = 0, sampled = 0;
        bool                              logging = false;
        bool                              sampledOverlay = false;
        bool                              sampledKnockout = false;
        Isolation                         sampledIsolation = Isolation::baseline;

        // The shadow pass precedes deferred lighting. Only remove native casters
        // after a recent dispatch confirmed a usable sun and projection.
        bool can_filter() const {
            return GetTickCount64() < validUntil;
        }

        void init(ID3D11Device *dev, UINT w, UINT h) {
            check(dev->CreateComputeShader(dxr_view, sizeof(dxr_view), nullptr, &prepare));
            if (FAILED(dev->CreateComputeShader(dxr_pack, sizeof(dxr_pack), nullptr, &pack)))
                log::get()->warn("DXR lab: vehicle packing unavailable");
            CD3D11_BUFFER_DESC jobs(65536, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC,
                                    D3D11_CPU_ACCESS_WRITE);
            if (FAILED(dev->CreateComputeShader(dxr_dedup, sizeof(dxr_dedup), nullptr, &uniquePack)) ||
                FAILED(dev->CreateBuffer(&jobs, nullptr, &candidates)))
                log::get()->warn("DXR lab: deduplication unavailable, retaining all triangles");
            CD3D11_TEXTURE2D_DESC d(DXGI_FORMAT_R16G16B16A16_FLOAT,
                                    w,
                                    h,
                                    1,
                                    1,
                                    D3D11_BIND_SHADER_RESOURCE);
            check(dev->CreateTexture2D(&d, nullptr, &probe));
            check(dev->CreateShaderResourceView(probe.Get(), nullptr, &lighting));
            d.Format    = DXGI_FORMAT_R32_FLOAT;
            d.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            check(dev->CreateTexture2D(&d, nullptr, &depth));
            check(dev->CreateTexture2D(&d, nullptr, &params));
            check(dev->CreateUnorderedAccessView(depth.Get(), nullptr, &depthOut));
            check(dev->CreateUnorderedAccessView(params.Get(), nullptr, &paramsOut));
            d.Width          = 23;
            d.Height         = 1;
            d.BindFlags      = 0;
            d.Usage          = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            check(dev->CreateTexture2D(&d, nullptr, &telemetry));
            d.Width  = w;
            d.Height = rows * 2;
            d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            check(dev->CreateTexture2D(&d, nullptr, &comparison));
        }

        void report(ID3D11DeviceContext *ctx, ID3D11Resource *original, UINT w, UINT h) {
            const auto now = GetTickCount64();
            if (pending) {
                D3D11_MAPPED_SUBRESOURCE read {};
                if (FAILED(ctx->Map(telemetry.Get(),
                                    0,
                                    D3D11_MAP_READ,
                                    D3D11_MAP_FLAG_DO_NOT_WAIT,
                                    &read)))
                    return;
                const auto *p = static_cast<const float *>(read.pData);
                validUntil = std::abs(p[17]) == 1 ? sampled + 500 : 0;
                if (!logging) {
                    ctx->Unmap(telemetry.Get(), 0);
                    pending = false;
                    return;
                }
                D3D11_MAPPED_SUBRESOURCE samples {};
                if (FAILED(ctx->Map(comparison.Get(),
                                    0,
                                    D3D11_MAP_READ,
                                    D3D11_MAP_FLAG_DO_NOT_WAIT,
                                    &samples))) {
                    ctx->Unmap(telemetry.Get(), 0);
                    return;
                }
                UINT changed = 0, brighter = 0, partial = 0, highlighted = 0;
                UINT nativeFull = 0, nativePartial = 0, dxrChanged = 0;
                for (UINT i = 0; i < rows; ++i) {
                    const auto *pair = static_cast<const unsigned char *>(samples.pData) +
                                       2 * i * samples.RowPitch;
                    for (UINT x = 0; x < w; ++x) {
                        const auto *alpha = pair + x * 8 + 6;
                        // Alpha is a nonnegative FP16, whose bits sort in value order.
                        std::uint16_t before, after;
                        std::memcpy(&before, alpha, 2);
                        std::memcpy(&after, alpha + samples.RowPitch, 2);
                        if (sampledOverlay &&
                            std::memcmp(pair + x * 8, pair + samples.RowPitch + x * 8, 6) != 0) {
                            ++highlighted;
                            // Includes all retained native casters, not just vehicles.
                            nativeFull += before == (p[17] > 0 ? 0 : 0x3c00);
                            nativePartial += before > 0 && before < 0x3c00;
                            dxrChanged += before != after;
                        }
                        changed += before != after;
                        partial += before != after && after > 0 && after < 0x3c00;
                        brighter += p[17] > 0 ? after > before : after < before;
                    }
                }
                if (sampledOverlay)
                    log::get()->info("DXR lab: dynamic overlay highlighted {}/{} sampled pixels, "
                                     "native overlap {} full, {} partial, {} clear, "
                                     "DXR changed {} highlighted, knockout={}",
                                     highlighted, rows * w, nativeFull, nativePartial,
                                     highlighted - nativeFull - nativePartial, dxrChanged, sampledKnockout);
                ctx->Unmap(comparison.Get(), 0);
                log::get()->info("DXR lab: deferred view {} camera ({:.2f},{:.2f},{:.2f}) "
                                 "sun ({:.4f},{:.4f},{:.4f}) depth ({:.6f},{:.6f}) "
                                 "shadow factor ({:.3f},{:.3f}), visibility changed {}/{} samples "
                                 "({} lightened, {} darkened, {} partial), "
                                 "ray basis {} (projection jitter {:.4f},{:.4f} px)",
                                 std::abs(p[17]) == 1 ? "valid" : "rejected",
                                 p[0],
                                 p[1],
                                 p[2],
                                 p[12],
                                 p[13],
                                 p[14],
                                 p[15],
                                 p[16],
                                 p[18],
                                 p[19],
                                 changed,
                                 rows * w,
                                 brighter,
                                 changed - brighter,
                                 partial,
                                 p[22] == 1 ? "inverse projection" : "deferred UV",
                                 p[20],
                                 p[21]);
                ctx->Unmap(telemetry.Get(), 0);
                pending = false;
            }
            if (now - sampled < 100)
                return;
            const D3D11_BOX box {0, 0, 0, 23, 1, 1};
            ctx->CopySubresourceRegion(telemetry.Get(), 0, 0, 0, 0, params.Get(), 0, &box);
            sampled = now;
            pending = true;
            logging = now >= next || sampledOverlay != showVehicleHits ||
                      sampledKnockout != vehicleKnockout || sampledIsolation != isolation;
            sampledIsolation = isolation;
            sampledOverlay = showVehicleHits;
            sampledKnockout = vehicleKnockout;
            if (logging) {
                // Sample matching scanlines from both masks before the game's
                // lighting draw. Only read them after the GPU has moved on.
                for (UINT i = 0; i < rows; ++i) {
                    const UINT      y = (2 * i + 1) * h / (2 * rows);
                    const D3D11_BOX line {0, y, 0, w, y + 1, 1};
                    ctx->CopySubresourceRegion(comparison.Get(), 0, 0, 2 * i, 0, original, 0, &line);
                    ctx->CopySubresourceRegion(comparison.Get(),
                                               0,
                                               0,
                                               2 * i + 1,
                                               0,
                                               probe.Get(),
                                               0,
                                               &line);
                }
                next = now + 5000;
            }
        }

        // Bind only the deferred draw's live constant ranges. D3D11.1 can
        // suballocate multiple views in the same backing constant buffer.
        bool dispatch(ID3D11DeviceContext1     *ctx,
                      ID3D11ShaderResourceView *z,
                      UINT                      w,
                      UINT                      h,
                      HMODULE                   module,
                      UINT                      screen,
                      ID3D11ShaderResourceView *positions = nullptr,
                      UINT                      vertices = 0,
                      const VehicleBatches     *batches = nullptr) {
            ID3D11Buffer *cb[3] {}, *old[3] {};
            UINT          start[3] {}, count[3] {}, oldStart[3] {}, oldCount[3] {};
            ctx->PSGetConstantBuffers1(1, 2, cb, start, count);
            ctx->PSGetConstantBuffers1(screen, 1, cb + 2, start + 2, count + 2);
            if (!cb[0] || !cb[1] || !cb[2]) {
                for (auto *b : cb)
                    if (b)
                        b->Release();
                return false;
            }
            ComPtr<ID3D11ComputeShader>      cs;
            ComPtr<ID3D11ShaderResourceView> srv;
            ID3D11UnorderedAccessView       *saved[2] {};
            ctx->CSGetShader(&cs, nullptr, nullptr);
            ctx->CSGetShaderResources(0, 1, &srv);
            ctx->CSGetUnorderedAccessViews(0, 2, saved);
            ctx->CSGetConstantBuffers1(1, 3, old, oldStart, oldCount);
            ID3D11UnorderedAccessView *outputs[] {depthOut.Get(), paramsOut.Get()};
            ctx->CSSetShader(prepare.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 1, &z);
            ctx->CSSetConstantBuffers1(1, 3, cb, start, count);
            ctx->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
            ctx->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
            if (!pack || !positions || !active || active->context.Get() != ctx ||
                active->width != w || active->height != h || !active->vehicles.upload ||
                vertices > VehicleAS::maxVertices || vertices % 3)
                vertices = 0;
            usedDedup = false;
            if (vertices) {
                ComPtr<ID3D11ShaderResourceView> previous;
                ComPtr<ID3D11UnorderedAccessView> oldUpload;
                ctx->CSGetUnorderedAccessViews(2, 1, &oldUpload);
                ctx->CSSetUnorderedAccessViews(2, 1, active->vehicles.upload.GetAddressOf(), nullptr);
                const UINT groups = prepareCandidates(ctx, batches, vertices);
                const UINT slot = groups ? 2 : 1;
                ctx->CSGetShaderResources(slot, 1, &previous);
                if (groups) {
                    ComPtr<ID3D11Buffer> previousCB;
                    UINT offset {}, length {};
                    ctx->CSGetConstantBuffers1(0, 1, &previousCB, &offset, &length);
                    ctx->CSSetConstantBuffers(0, 1, candidates.GetAddressOf());
                    ctx->CSSetShaderResources(slot, 1, batches->raw.GetAddressOf());
                    ctx->CSSetShader(uniquePack.Get(), nullptr, 0);
                    ctx->Dispatch(groups, 1, 1);
                    ctx->CSSetConstantBuffers1(0, 1, previousCB.GetAddressOf(), &offset, &length);
                    ++uniqueDispatches;
                    usedDedup = true;
                } else {
                    ctx->CSSetShaderResources(slot, 1, &positions);
                    ctx->CSSetShader(pack.Get(), nullptr, 0);
                    ctx->Dispatch((vertices + 63) / 64, 1, 1);
                    ++regularDispatches;
                }
                ctx->CSSetUnorderedAccessViews(2, 1, oldUpload.GetAddressOf(), nullptr);
                ctx->CSSetShaderResources(slot, 1, previous.GetAddressOf());
            }
            ctx->CSSetUnorderedAccessViews(0, 2, saved, nullptr);
            ctx->CSSetConstantBuffers1(1, 3, old, oldStart, oldCount);
            ctx->CSSetShaderResources(0, 1, srv.GetAddressOf());
            ctx->CSSetShader(cs.Get(), nullptr, 0);
            for (auto *b : cb)
                b->Release();
            for (auto *b : old)
                if (b)
                    b->Release();
            for (auto *u : saved)
                if (u)
                    u->Release();
            if (vertices && GetTickCount64() >= nextDedupReport) {
                nextDedupReport = GetTickCount64() + 5000;
                log::get()->info("DXR lab: vehicle pack frames {} GPU dedup, {} pass-through",
                                 uniqueDispatches, regularDispatches);
                uniqueDispatches = regularDispatches = 0;
            }
            return draw(ctx, probe.Get(), depth.Get(), params.Get(), nullptr, module, 3, {}, vertices);
        }
    };
} // namespace dxr_lab
