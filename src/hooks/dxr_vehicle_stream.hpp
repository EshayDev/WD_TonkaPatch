#pragma once
#include "hooks/dxr_casters.hpp"
#include "hooks/dxr_stream.hpp"
#include "hooks/dxr_vehicle_as.hpp"
#include "hooks/dxr_hair_bindings.hpp"
#include <cstring>

namespace dxr_lab {
    // Estimate remaining traffic from complete frames, not just successful
    // captures. Grow immediately after a spike; release unused space gradually.
    struct TrafficBudget {
        UINT reserve = 262144, used {};
        UINT64 requested {};
        void begin() { used = 0; requested = 0; }
        void finish() {
            constexpr UINT limit = VehicleAS::maxVertices;
            const UINT cars = static_cast<UINT>((std::min)(requested, UINT64(limit)));
            reserve = (std::max)(reserve - reserve / 16,
                                 (std::min)(limit, cars + cars / 16 + 16384));
        }
        UINT remaining() const { return reserve > used ? reserve - used : 0; }
    };

    struct VehicleStream {
        static constexpr UINT capacity = VehicleAS::maxVertices;
        VehicleBatches batches;

        void reset() { *this = VehicleStream {}; }

        void begin(ID3D11DeviceContext *ctx, UINT w, UINT h) {
            if (context.Get() != ctx)
                reset();
            recording = ready = false;
            vertices = draws = overflow = 0;
            people = weighted = objects = {};
            batches.count = 0;
            demand = 0;
            traffic.begin();
            hairDraws = hairFallback = 0;
            if (!ctx || !w || !h || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
                return;
            context = ctx;
            if (!hairInitialized && enablePedestrians) {
                hairInitialized = true;
                ComPtr<ID3D11Device> dev;
                ctx->GetDevice(&dev);
                for (UINT i = 0; i < 2; ++i) {
                    const HRESULT hr = createHairGS(dev.Get(), i != 0, hairGS[i].GetAddressOf());
                    if (FAILED(hr))
                        log::get()->warn("DXR lab: hair GS {} unavailable ({:#x}), using native", i, unsigned(hr));
                }
            }
            if (serial != maskSequence.serial)
                auditCount = 0;
            survey = maskSequence.active && (maskSequence.step == 1 || maskSequence.step == 4) &&
                     surveyed != maskSequence.serial && GetTickCount64() - maskSequence.since >= 1200;
            pairCount = dropped = 0;
            if (pending)
                reportDuplicates(ctx);
            sampling = !pending && !auditFailed && GetTickCount64() >= nextAudit;
            if (maskSequence.compoundOverlay())
                sampling = !pending && !auditFailed && sampledCompound != maskSequence.serial;
            recording = true;
        }

        // One frame per overlay. Include unclassified and non-indexed draws
        // without letting a diagnostic select the atlas used for replacement.
        void observeAtlas(DirectCasters &shadows, UINT method, UINT count, UINT instances) {
            if (!recording || !survey || !shadows.armed || !shadows.onAtlas(false))
                return;
            ComPtr<ID3D11VertexShader> vs;
            ComPtr<ID3D11PixelShader> ps;
            context->VSGetShader(&vs, nullptr, nullptr);
            context->PSGetShader(&ps, nullptr, nullptr);
            auto identity = [](ID3D11DeviceChild *shader) {
                AtlasShader id {};
                UINT n = sizeof(id);
                if (shader && (FAILED(shader->GetPrivateData(atlas_shader_id, &n, &id)) || n != sizeof(id)))
                    id.length = UINT_MAX; // Bound, but not tagged. Zero means unbound.
                return id;
            };
            const auto v = identity(vs.Get()), p = identity(ps.Get());
            UINT i = 0;
            while (i < pairCount && !(pairs[i].vs == v && pairs[i].ps == p && pairs[i].method == method))
                ++i;
            if (i == pairs.size()) {
                ++dropped;
                return;
            }
            if (i == pairCount)
                pairs[pairCount++] = {v, p, method};
            ++pairs[i].draws;
            pairs[i].instances += instances;
            pairs[i].vertices += UINT64(count) * instances;
        }

        // Redirect this exact atlas draw. Never suppress an unmatched or partial batch.
        template<class Draw>
        bool replace(DirectCasters &shadows, Batch batch, Draw original) {
            auto *ctx = shadows.context.Get();
            if (!recording || !shadows.armed || !ctx || !batch.instances || !batch.indices ||
                batch.indices % 3)
                return false;
            ComPtr<ID3D11VertexShader> vs;
            ctx->VSGetShader(&vs, nullptr, nullptr);
            DynamicVS tag {};
            UINT bytes = sizeof(tag);
            if (!vs || FAILED(vs->GetPrivateData(dynamic_id, &bytes, &tag)) ||
                bytes != sizeof(tag) || tag.viewport >= D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT)
                return false;
            if (tag.compound != maskSequence.compoundOverlay())
                return false;
            auto *group = tag.pedestrianCaster ? &people : tag.skinnedCaster ? &weighted :
                          (tag.objectCaster || tag.compound) ? &objects : nullptr;
            if ((!group && (!tag.vehicleCaster || !enableVehicles)) ||
                ((group == &people || group == &weighted) && !enablePedestrians) ||
                (group == &objects && !enableObjects) || !shadows.onAtlas())
                return false;
            HairBindings bindings;
            const bool blue = tag.atlasId == 0xddc6c454;
            const bool hair = tag.pedestrianCaster && (blue || tag.atlasId == 0x5d3662d5);
            if (group) {
                ++group->seen;
                // Streaming only positions would turn cutouts into solid sheets.
                // Only known hair pairs reproduce coverage. Compounds are replay-only.
                ComPtr<ID3D11PixelShader> ps;
                ctx->PSGetShader(&ps, nullptr, nullptr);
                // Log once per permutation and outcome, even for a brief LOD.
                const UINT state = (ps ? 1u : 0u) | (batch.instances > 1 ? 2u : 0u);
                if (maskSequence.active && tag.atlasId && auditCount < audit.size()) {
                    const UINT64 key = (UINT64(tag.atlasId) << 2) | state;
                    if (std::find(audit.begin(), audit.begin() + auditCount, key) == audit.begin() + auditCount) {
                        audit[auditCount++] = key;
                        log::get()->info("DXR lab: {} VS {:08x} b{} PS={} instances={} indices={}",
                                         group == &objects ? "object" : group == &people ? "person" : "weighted",
                                         tag.atlasId, tag.viewport, ps != nullptr, batch.instances, batch.indices);
                    }
                }
                const bool masked = hair && batch.instances == 1 && hairGS[blue] &&
                                    bindings.prepare(ctx, vs.Get(), ps.Get(), blue);
                if (hair && !masked)
                    ++hairFallback;
                if (((ps || hair) && !masked) || (!tag.compound && batch.instances != 1)) {
                    group->pixelShader += ps != nullptr;
                    group->instanced += batch.instances != 1;
                    return false;
                }
            }
            if (tag.packedVariant)
                ++seen[tag.packedVariant - 1];
            if (!group)
                ++eligible;
            D3D11_PRIMITIVE_TOPOLOGY topology {};
            ctx->IAGetPrimitiveTopology(&topology);
            if (topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST)
                return false;

            // Explicit offsets require fixed output counts, even for transparent hair.
            // A predicated draw could leave a hole containing last frame's data.
            ComPtr<ID3D11Predicate> predicate;
            BOOL                    value {};
            ctx->GetPredication(&predicate, &value);
            if (predicate)
                return false;
            ComPtr<ID3D11GeometryShader> gs;
            ctx->GSGetShader(&gs, nullptr, nullptr);
            if (gs)
                return false;
            ID3D11Buffer *old[D3D11_SO_BUFFER_SLOT_COUNT] {};
            ctx->SOGetTargets(ARRAYSIZE(old), old);
            bool busy = false;
            for (auto *b : old)
                if (b) {
                    b->Release();
                    busy = true;
                }
            if (busy)
                return false;
            bytes = sizeof(ID3D11GeometryShader *);
            if (hair)
                gs = hairGS[blue];
            else if (FAILED(vs->GetPrivateData(stream_id, &bytes, gs.GetAddressOf())) || !gs)
                return false;
            const UINT64 requested = UINT64(batch.indices) * batch.instances * (hair ? 4 : 1);
            if (!group && requested <= capacity)
                traffic.requested += requested;
            demand += requested;
            peakDemand = (std::max)(peakDemand, demand);
            if (group && enableVehicles && requested + traffic.remaining() > capacity - vertices) {
                ++group->budget;
                return false;
            }
            if (requested > capacity - vertices) {
                ++overflow;
                ++totalOverflow;
                return false;
            }
            if (!srv) {
                ComPtr<ID3D11Device> dev;
                ctx->GetDevice(&dev);
                // Keep the game's skinning, damage and tire deformation. Make
                // the facetted projection output (world.xy, (1+z/1024)^8, 1).
                float camera[64][4] {};
                camera[0][0] = camera[1][1] = camera[2][3] = 1;
                camera[2][2] = 1.f / 1024;
                camera[55][0] = camera[55][1] = 1;
                CD3D11_BUFFER_DESC cb(sizeof(camera), D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_IMMUTABLE);
                D3D11_SUBRESOURCE_DATA init {camera, 0, 0};
                check(dev->CreateBuffer(&cb, &init, &projection));
                CD3D11_BUFFER_DESC desc(capacity * 16,
                                        D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_SHADER_RESOURCE);
                check(dev->CreateBuffer(&desc, nullptr, &output));
                CD3D11_SHADER_RESOURCE_VIEW_DESC view(
                    D3D11_SRV_DIMENSION_BUFFER, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, capacity);
                check(dev->CreateShaderResourceView(output.Get(), &view, &srv));
                view.Format = DXGI_FORMAT_R32G32B32A32_UINT;
                if (FAILED(dev->CreateShaderResourceView(output.Get(), &view, &batches.raw)))
                    log::get()->warn("DXR lab: no integer vehicle view, retaining all triangles");
            }
            ComPtr<ID3D11Buffer> saved;
            UINT start {}, count {};
            ctx->VSGetConstantBuffers1(tag.viewport, 1, &saved, &start, &count);
            if (!saved)
                return false;
            struct Restore {
                ID3D11DeviceContext1 *ctx;
                ID3D11Buffer *cb;
                UINT slot, start, count;
                ~Restore() {
                    ctx->GSSetShader(nullptr, nullptr, 0);
                    ctx->SOSetTargets(0, nullptr, nullptr);
                    ctx->VSSetConstantBuffers1(slot, 1, &cb, &start, &count);
                }
            } restore {ctx, saved.Get(), tag.viewport, start, count};
            const UINT offset = vertices * 16;
            if (hair)
                bindings.bind(ctx);
            ctx->VSSetConstantBuffers(tag.viewport, 1, projection.GetAddressOf());
            ctx->SOSetTargets(1, output.GetAddressOf(), &offset);
            ctx->GSSetShader(gs.Get(), nullptr, 0);
            original();
            if (sampling && draws < spans.size())
                spans[draws] = {vertices, static_cast<UINT>(requested), batch.indices};
            if (draws < batches.sizes.size())
                batches.sizes[draws] = static_cast<UINT>(requested);
            vertices += static_cast<UINT>(requested);
            ++draws;
            batches.count = draws;
            if (group) {
                hairDraws += hair;
                ++group->draws;
                group->vertices += static_cast<UINT>(requested);
            } else {
                traffic.used += static_cast<UINT>(requested);
                ++captured;
            }
            if (tag.packedVariant)
                ++redirected[tag.packedVariant - 1];
            // Let the caller submit the original depth draw after RAII restoration.
            return !tag.compound;
        }

        UINT finish(ID3D11DeviceContext *ctx) {
            ready = false;
            if (!recording)
                return 0;
            recording = false;
            ready = ctx == context.Get() && vertices;
            if (enableVehicles && ctx == context.Get())
                traffic.finish();
            if (survey && pairCount) {
                surveyed = maskSequence.serial;
                log::get()->info("DXR lab: atlas survey step {} pairs={} dropped={}",
                                 maskSequence.step + 1, pairCount, dropped);
                for (UINT i = 0; i < pairCount; ++i) {
                    const auto &[v, p, method, calls, instances, total] = pairs[i];
                    log::get()->info("DXR lab: atlas VS {:08x}{:08x}{:08x}{:08x}/{} "
                                     "PS {:08x}{:08x}{:08x}{:08x}/{} method={} draws={} instances={} vertices={}",
                                     v.words[0], v.words[1], v.words[2], v.words[3], v.length,
                                     p.words[0], p.words[1], p.words[2], p.words[3], p.length,
                                     method, calls, instances, total);
                }
            }
            const auto now = GetTickCount64();
            if (ready && sampling && draws >= 2) {
                compoundReadback = maskSequence.compoundOverlay();
                if (compoundReadback)
                    sampledCompound = maskSequence.serial;
                nextAudit = now + 3000;
                sampleCount = (std::min)(draws, UINT(spans.size()));
                sampleVertices = vertices;
                if (!readback) {
                    ComPtr<ID3D11Device> dev;
                    ctx->GetDevice(&dev);
                    CD3D11_BUFFER_DESC d(capacity * 16, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
                    if (FAILED(dev->CreateBuffer(&d, nullptr, &readback))) {
                        auditFailed = true;
                        log::get()->warn("DXR lab: vehicle duplicate sampling unavailable");
                    }
                }
                if (readback) {
                    const D3D11_BOX range {0, 0, 0, vertices * 16, 1, 1};
                    ctx->CopySubresourceRegion(readback.Get(), 0, 0, 0, 0, output.Get(), 0, &range);
                    pending = true;
                }
            }
            if (now >= next || serial != maskSequence.serial) {
                serial = maskSequence.serial;
                next = now + (maskSequence.active ? 1000 : 5000);
                auto report = [](const char *label, const Group &g) {
                    log::get()->info("DXR lab: {} {}/{} draws, {} vertices, PS={} instanced={} budget={}",
                                     label, g.draws, g.seen, g.vertices, g.pixelShader, g.instanced, g.budget);
                };
                report("people", people);
                report("weighted", weighted);
                report("objects", objects);
                log::get()->info("DXR lab: hair {} draws, {} binding fallbacks, traffic used={} demand={} reserve={}",
                                 hairDraws, hairFallback, traffic.used, traffic.requested, traffic.reserve);
                log::get()->info("DXR lab: dynamic atlas replaced {} draws, {} vertices, "
                                 "{} native overflow draws ({} total), "
                                 "peak demand {} vertices, current limit {}",
                                 draws, vertices, overflow, totalOverflow,
                                 peakDemand, capacity);
                log::get()->info("DXR lab: vehicle atlas totals {}/{} eligible draws redirected, "
                                 "packed redirected/seen 045fb4ce {}/{}, be19a055 {}/{}, "
                                 "f5a8f8d4 {}/{}, e80a09c2 {}/{}",
                                 captured, eligible, redirected[0], seen[0], redirected[1], seen[1],
                                 redirected[2], seen[2], redirected[3], seen[3]);
            }
            return ready ? vertices : 0;
        }

        ID3D11ShaderResourceView *positions() const { return ready ? srv.Get() : nullptr; }

    private:
        struct Group { UINT seen {}, draws {}, vertices {}, pixelShader {}, instanced {}, budget {}; };
        Group people, weighted, objects;
        TrafficBudget traffic;
        ComPtr<ID3D11GeometryShader> hairGS[2];
        bool hairInitialized {};
        UINT hairDraws {}, hairFallback {};
        struct Pair {
            AtlasShader vs, ps;
            UINT method, draws {};
            UINT64 instances {}, vertices {};
        };
        std::array<Pair, 128> pairs {};
        UINT pairCount {}, dropped {}, surveyed {};
        bool survey {};
        std::array<UINT64, 96> audit {};
        UINT auditCount {};
        UINT serial {};

        // Compare whole post-skinning draws, never mesh IDs or constant-buffer
        // addresses. This is telemetry only: no previous frame can suppress a car.
        struct Span { UINT start, count, perInstance; };
        bool compoundReadback {};
        UINT sampledCompound {};
        std::array<Span, 512> spans {};
        ComPtr<ID3D11Buffer> readback;
        UINT sampleCount {}, sampleVertices {};
        ULONGLONG nextAudit {};
        bool sampling {}, pending {}, auditFailed {};

        void reportDuplicates(ID3D11DeviceContext *ctx) {
            D3D11_MAPPED_SUBRESOURCE data {};
            HRESULT hr = ctx->Map(readback.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &data);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
                return;
            pending = false;
            if (FAILED(hr)) {
                auditFailed = true;
                log::get()->warn("DXR lab: vehicle duplicate readback unavailable ({:#x})", unsigned(hr));
                return;
            }
            const auto *bytes = static_cast<const unsigned char *>(data.pData);
            // Identify upright, bollard-sized instances from actual streamed
            // bounds. This is not a mesh classifier and cannot suppress a draw.
            if (compoundReadback) {
                UINT found = 0;
                for (UINT i = 0; i < sampleCount; ++i) {
                    const auto &s = spans[i];
                    for (UINT j = s.start; j < s.start + s.count; j += s.perInstance) {
                        float lo[3] {16384,16384,16384}, hi[3] {-16384,-16384,-16384};
                        for (UINT k = j; k < j + s.perInstance; ++k) {
                            const auto *p = reinterpret_cast<const float *>(bytes + 16 * k);
                            for (int axis = 0; axis < 3; ++axis) {
                                lo[axis] = (std::min)(lo[axis], p[axis]);
                                hi[axis] = (std::max)(hi[axis], p[axis]);
                            }
                        }
                        const auto z = [](float v) { return (std::sqrt(std::sqrt(std::sqrt(v))) - 1) * 1024; };
                        const float w = hi[0]-lo[0], d = hi[1]-lo[1], h = z(hi[2])-z(lo[2]);
                        if (w > .05f && w < .65f && d > .05f && d < .65f && h > .5f && h < 2.f) {
                            if (++found <= 80)
                                log::get()->info("DXR lab: compound candidate indices={} centre={:.3f},{:.3f} "
                                                 "base={:.3f} size={:.3f},{:.3f},{:.3f}",
                                                 s.perInstance, (lo[0]+hi[0])/2, (lo[1]+hi[1])/2, z(lo[2]), w,d,h);
                        }
                    }
                }
                ctx->Unmap(readback.Get(), 0);
                log::get()->info("DXR lab: compound survey {} draws, {} narrow upright instances", sampleCount, found);
                return;
            }
            UINT repeats = 0, redundant = 0, examined = 0;
            for (UINT i = 0; i < sampleCount; ++i) {
                const auto &a = spans[i];
                examined += a.count;
                for (UINT j = 0; j < i; ++j) {
                    const auto &b = spans[j];
                    if (a.count != b.count ||
                        std::memcmp(bytes + a.start * 16, bytes + b.start * 16, a.count * 16))
                        continue;
                    ++repeats;
                    redundant += a.count;
                    break;
                }
            }
            ctx->Unmap(readback.Get(), 0);
            log::get()->info("DXR lab: exact dynamic duplicates {}/{} draws, {}/{} vertices "
                             "({} captured vertices)", repeats, sampleCount, redundant, examined, sampleVertices);
        }

        ComPtr<ID3D11DeviceContext>      context;
        ComPtr<ID3D11Buffer>             output;
        ComPtr<ID3D11ShaderResourceView> srv;
        ComPtr<ID3D11Buffer>             projection;
        UINT vertices {}, draws {}, overflow {};
        UINT64 demand {}, peakDemand {}, totalOverflow {};
        UINT64 eligible {}, captured {};
        std::array<UINT64, 4> seen {}, redirected {};
        ULONGLONG next {};
        bool recording {}, ready {};
    };
} // namespace dxr_lab
