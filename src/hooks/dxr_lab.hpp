#pragma once
#include <array>
#include <d3d11.h>

#include "logger.hpp"

#include "dxr_shader.h"
#include "dxr_filter.h"
#include "dxr_vehicle.h"
#include "hooks/dxr_vehicle_as.hpp"
#include "hooks/dxr_scene.hpp"
#include "hooks/dxr_sun.hpp"

namespace dxr_lab {
    using Constants = std::array<float, 20>;
    inline constexpr int off = 0, hard = 1, soft = 2;
    struct SunPreset {
        const char *name;
        float       radiusTangent;
    };
    inline constexpr SunPreset presets[] {
        {"off", 0.f},
        {"DXR hard", 0.f},
        {"DXR soft (8 rays, 0.266 deg, spatial)", .004642609f},
    };
    inline int mode = soft;
    inline bool rawSoft = false;
    inline bool enableVehicles = true;
    inline bool enablePedestrians = true;
    inline bool enableObjects = true;
    inline bool dynamicEnabled() { return enableVehicles || enablePedestrians || enableObjects; }
    inline bool showVehicleHits = false;
    inline bool vehicleKnockout = false;
    enum class Isolation { baseline, atlasOnly, rangeOnly, bothMaps, firstBlur, secondBlur, sunMask };
    inline Isolation isolation = Isolation::baseline;
    inline constexpr const char *isolationNames[] {
        "captured vehicles only", "bypass atlas", "bypass long range", "bypass both maps",
        "white input to first blur", "white input to second blur", "bypass native sun mask"};
    inline bool deduplicate = true;

    struct MaskSequence {
        // Only one class enters the dynamic TLAS during each isolated test.
        // Other classes retain their native casters, including parked cars.
        struct Step { bool vehicles, people, objects, overlay, knockout, fixedOverlay; };
        static constexpr Step steps[] {
            {false,false,false,false,false,false},
            {false,true, false,true, false,false},
            {false,true, false,false,true, false},
            {false,true, false,false,false,false},
            {false,false,true, true, false,false},
            {false,false,true, false,true, false},
            {false,false,true, false,false,false},
            {false,false,false,false,false,true },
            {false,false,true, true, true, false},
            {true, true, true, false,false,false},
        };
        unsigned step = 0;
        bool active = false, savedVehicles {}, savedHits {};
        bool savedPeople {}, savedObjects {};
        int savedMode {};
        ULONGLONG since {};
        unsigned serial {};
        bool fixedOverlay() const { return active && steps[step].fixedOverlay; }
        // Replay only: retain native depth and exclude the diagnostic hits from lighting.
        bool compoundOverlay() const { return active && steps[step].overlay && steps[step].knockout; }

        void tick(ULONGLONG now, bool toggle) {
            if (!active) {
                if (!toggle)
                    return;
                savedMode = mode;
                savedVehicles = enableVehicles;
                savedPeople = enablePedestrians;
                savedObjects = enableObjects;
                savedHits = showVehicleHits;
                active = true;
                step = 0;
            } else {
                if (!toggle && now - since < 3000)
                    return;
                if (toggle || ++step == std::size(steps)) {
                    active = vehicleKnockout = false;
                    mode = savedMode;
                    enableVehicles = savedVehicles;
                    enablePedestrians = savedPeople;
                    enableObjects = savedObjects;
                    showVehicleHits = savedHits;
                    isolation = Isolation::baseline;
                    log::get()->info("DXR lab: caster test {}, settings restored", toggle ? "cancelled" : "complete");
                    return;
                }
            }
            since = now;
            ++serial;
            mode = soft;
            const auto &s = steps[step];
            enableVehicles = s.vehicles;
            enablePedestrians = s.people;
            enableObjects = s.objects;
            showVehicleHits = s.overlay;
            vehicleKnockout = s.knockout;
            isolation = Isolation::baseline;
            if (compoundOverlay())
                log::get()->info("DXR lab: compound overlay (orange), native casters retained");
            log::get()->info("DXR lab: caster test {}/{} cars={} people={} objects={} overlay={} knockout={} fixed={}",
                             step + 1, std::size(steps), s.vehicles, s.people, s.objects, s.overlay, s.knockout,
                             s.fixedOverlay);
        }
    };
    inline MaskSequence maskSequence;

    // The first, second and fourth rows convert world coordinates to clip X,Y,W.
    // Invert just their linear part. The ray parameter is clip W, not distance.
    inline bool camera(const float *m, Constants &out) {
        double a[3][7] {};
        for (int i = 0; i < 3; ++i) {
            const float *row = m + 4 * (i == 2 ? 3 : i);
            for (int j = 0; j < 3; ++j)
                a[i][j] = row[j];
            a[i][3]     = -row[3];
            a[i][4 + i] = 1;
        }
        for (int i = 0; i < 3; ++i) {
            for (int j = i + 1; j < 3; ++j)
                if (std::abs(a[j][i]) > std::abs(a[i][i]))
                    std::swap(a[i], a[j]);
            double pivot = a[i][i];
            if (std::abs(pivot) < 1e-9)
                return false;
            for (auto &v : a[i])
                v /= pivot;
            for (int j = 0; j < 3; ++j)
                if (j != i) {
                    double factor = a[j][i];
                    for (int k = 0; k < 7; ++k)
                        a[j][k] -= factor * a[i][k];
                }
        }
        double offset = m[11];
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 4; ++j)
                out[j * 3 + i] = float(a[i][3 + j]);
            out[12 + i] = m[8 + i];
            offset += m[8 + i] * a[i][3];
        }
        out[15] = float(offset);
        for (int i = 0; i < 16; ++i)
            if (!std::isfinite(out[i]))
                return false;
        return std::abs(offset) > 1e-7;
    }

    struct Pass : Scene {
        std::filesystem::path       path;
        Constants                   params {};
        ComPtr<ID3D11Query>         ready;
        ComPtr<ID3D11DeviceContext> context;
        ComPtr<ID3D12PipelineState> filter;
        ComPtr<ID3D12PipelineState> unpack;
        VehicleAS                   vehicles;
        bool                        vehicleFailed {};
        Resource                    coverage;
        unsigned                    width {}, height {};
        static constexpr UINT tableSize = 5;

        void writeTable(const fsr_sr::Frame &f, UINT step, UINT offset) {
            auto slot = descriptors->GetCPUDescriptorHandleForHeapStart();
            slot.ptr += offset * step;
            device->CreateUnorderedAccessView(f.output, nullptr, nullptr, slot);
            slot.ptr += step;
            device->CreateShaderResourceView(f.depth, nullptr, slot);
            slot.ptr += step;
            device->CreateShaderResourceView(f.color, nullptr, slot);
            slot.ptr += step;
            device->CreateShaderResourceView(f.motion, nullptr, slot);
            slot.ptr += step;
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav {};
            uav.Format        = DXGI_FORMAT_R16G16B16A16_FLOAT;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(coverage.Get(), nullptr, &uav, slot);
        }

        void record(const fsr_sr::Frame &f) {
            ComPtr<List> list;
            check(f.list->QueryInterface(IID_PPV_ARGS(&list)));
            const bool spatial = params[19] == 2.f && params[1] > 0.f;
            constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            const auto step = f.device->GetDescriptorHandleIncrementSize(type);
            if (!top) {
                buildScene(f, list.Get(), path);
                check(device->CreateRootSignature(0,
                                                  dxr_shader,
                                                  sizeof(dxr_shader),
                                                  IID_PPV_ARGS(&root)));
                D3D12_COMPUTE_PIPELINE_STATE_DESC p {};
                p.pRootSignature = root.Get();
                p.CS             = {dxr_shader, sizeof(dxr_shader)};
                check(device->CreateComputePipelineState(&p, IID_PPV_ARGS(&pipeline)));
                D3D12_DESCRIPTOR_HEAP_DESC h {type,
                                              2 * tableSize + 1,
                                              D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                                              0};
                check(device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&descriptors)));
                writeTable(f, step, 0); // Null u1 for hard and debug rays.
                log::get()->info("DXR lab: {} meshes, {} instances ({} WindowLight, {} street), {}x{}",
                                 bottom.size(),
                                 instances.size(),
                                 windowInstances,
                                 streetInstances,
                                 width,
                                 height);
            }
            // Allocate on first soft frame without changing a table still in flight.
            if (spatial && !coverage) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC p {};
                p.pRootSignature = root.Get();
                p.CS             = {dxr_filter, sizeof(dxr_filter)};
                check(device->CreateComputePipelineState(&p, IID_PPV_ARGS(&filter)));
                D3D12_HEAP_PROPERTIES heap {};
                heap.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC d {};
                d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                d.Width     = width;
                d.Height    = height;
                d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
                d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                d.Flags  = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                check(device->CreateCommittedResource(&heap,
                                                       D3D12_HEAP_FLAG_NONE,
                                                       &d,
                                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                       nullptr,
                                                       IID_PPV_ARGS(&coverage)));
                writeTable(f, step, tableSize);
            }
            list->SetDescriptorHeaps(1, descriptors.GetAddressOf());
            list->SetComputeRootSignature(root.Get());
            list->SetPipelineState(pipeline.Get());
            list->SetComputeRootShaderResourceView(0, top->GetGPUVirtualAddress());
            auto table = descriptors->GetGPUDescriptorHandleForHeapStart();
            if (spatial)
                table.ptr += tableSize * step;
            list->SetComputeRootDescriptorTable(1, table);
            // Native camera data comes from viewData; its first root constant
            // is free to advertise the optional window geometry in this pack.
            if (params[19] == 2.f)
                params[0] = windowInstances ? 1.f : 0.f;
            UINT count = params[19] == 2.f ? UINT(params[3]) : 0;
            if (params[19] == 2.f && dynamicEnabled() && !vehicleFailed && !unpack) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC p {};
                p.pRootSignature = root.Get();
                p.CS = {dxr_vehicle, sizeof(dxr_vehicle)};
                auto slot = descriptors->GetCPUDescriptorHandleForHeapStart();
                slot.ptr += 2 * tableSize * step;
                vehicleFailed = FAILED(device->CreateComputePipelineState(&p, IID_PPV_ARGS(&unpack))) ||
                                !vehicles.prepare(*this, context.Get(), slot);
                if (vehicleFailed)
                    log::get()->warn("DXR lab: vehicle setup failed, keeping static scene");
                else
                    log::get()->info("DXR lab: vehicle replacement ready ({} triangles max)",
                                     VehicleAS::maxVertices / 3);
            }
            if (count && vehicleFailed)
                params[3] = 0;
            list->SetComputeRoot32BitConstants(2, UINT(params.size()), params.data(), 0);
            auto dynamicScene = top->GetGPUVirtualAddress();
            if (count && !vehicleFailed) {
                auto slot = descriptors->GetGPUDescriptorHandleForHeapStart();
                slot.ptr += 2 * tableSize * step;
                list->SetComputeRootDescriptorTable(5, slot);
                vehicles.transitionTransfer(list.Get(), true);
                list->SetComputeRootUnorderedAccessView(3, vehicles.vertices());
                list->SetPipelineState(unpack.Get());
                list->Dispatch((count / 3 + 63) / 64, 1, 1);
                vehicles.transitionTransfer(list.Get(), false);
                dynamicScene = vehicles.build(*this, list.Get(), count);
                list->SetPipelineState(pipeline.Get());
            }
            list->SetComputeRootShaderResourceView(4, dynamicScene);
            list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
            if (count && !vehicleFailed)
                barrier(list.Get()); // Finish traversal before the next frame overwrites the AS.
            if (spatial) {
                D3D12_RESOURCE_BARRIER b {};
                b.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                b.UAV.pResource = coverage.Get();
                list->ResourceBarrier(1, &b);
                list->SetPipelineState(filter.Get());
                list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
                // The next soft frame reuses this UAV for writes.
                list->ResourceBarrier(1, &b);
            }
        }
    };

    // Explicit render-thread retirement; never release GPU objects under loader lock.
    inline Pass *active = nullptr;
    inline bool  failed = false;
    inline void  shutdown() {
        if (active) {
            fsr_sr::shutdown();
            delete active;
            active = nullptr;
        }
        failed = false;
    }
    inline bool record(const fsr_sr::Frame &f) {
        active->record(f);
        return true;
    }
    inline bool draw(ID3D11DeviceContext *ctx,
                     ID3D11Texture2D     *color,
                     ID3D11Texture2D     *depth,
                     ID3D11Texture2D     *motion,
                     const float         *matrix,
                     HMODULE              module,
                     int                  mode,
                     const Direction     &sun,
                     UINT                 vertices = 0) noexcept {
        if (failed || !mode)
            return false;
        try {
            Constants data {};
            const bool native = mode == 3;
            if (!native && !camera(matrix, data))
                return false;
            data[16] = sun[0];
            data[17] = sun[1];
            data[18] = sun[2];
            data[19] = native ? 2.f : mode == 2 ? 1.f : 0.f;
            if (native) {
                data[1] = presets[dxr_lab::mode].radiusTangent;
                data[2] = rawSoft ? 1.f : 0.f;
                data[3] = vertices <= VehicleAS::maxVertices && !(vertices % 3) ? float(vertices) : 0.f;
                data[4] = showVehicleHits && dynamicEnabled() && data[3] > 0 ? 1.f : 0.f;
                if (maskSequence.fixedOverlay())
                    data[4] = 2.f;
                if (maskSequence.compoundOverlay() && data[3] > 0)
                    data[4] = 3.f;
                data[5] = vehicleKnockout ? 1.f : 0.f;
                data[6] = vehicleKnockout && isolation == Isolation::sunMask ? 1.f : 0.f;
            }
            D3D11_TEXTURE2D_DESC c {}, d {}, v {};
            color->GetDesc(&c);
            depth->GetDesc(&d);
            motion->GetDesc(&v);
            if (c.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || d.Format != DXGI_FORMAT_R32_FLOAT ||
                v.Format != (native ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16G16_FLOAT))
                return false;
            if (active && (active->context.Get() != ctx || active->width != c.Width ||
                           active->height != c.Height))
                shutdown();
            bool first = !active;
            if (first) {
                active = new Pass;
                wchar_t name[MAX_PATH] {};
                auto    length = GetModuleFileNameW(module, name, MAX_PATH);
                require(length && length < MAX_PATH);
                active->path    = std::filesystem::path(name).parent_path() / L"WD_DXR.bin";
                active->context = ctx;
                active->width   = c.Width;
                active->height  = c.Height;
                ComPtr<ID3D11Device> dev;
                ctx->GetDevice(&dev);
                D3D11_QUERY_DESC q {D3D11_QUERY_EVENT, 0};
                check(dev->CreateQuery(&q, &active->ready));
            }
            active->params = data;
            // Keep descriptor formats stable across modes. Debug rays use root
            // constants, so the third SRV only needs a valid R32 placeholder.
            require(fsr_sr::evaluate(ctx, {color, depth, native ? motion : depth, color,
                                           0, 0, first, false}, record));
            // This event follows the bridge's GPU wait and therefore the AS build.
            if (first)
                ctx->End(active->ready.Get());
            else if (active->ready && ctx->GetData(active->ready.Get(),
                                                   nullptr,
                                                   0,
                                                   D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
                active->staging.clear();
                active->ready.Reset();
            }
            return true;
        } catch (HRESULT hr) {
            log::get()->warn("DXR lab: GPU setup failed ({:#x})", unsigned(hr));
        } catch (...) {
            log::get()->warn("DXR lab: check WD_DXR.bin, the bridge and DXR 1.1 support");
        }
        shutdown();
        failed = true;
        return false;
    }
    inline const char *mode_name(int value) {
        return presets[value].name;
    }
    inline void update_mode() {
        static bool wasMode = false, wasVehicles = false, wasHits = false, announced = false;
        static bool wasDedup = false, wasKnockout = false;
        bool dedup = (GetAsyncKeyState(VK_F24) & 0x8000) != 0;
        const bool advance = dedup && !wasDedup;
        wasDedup = dedup;
        const bool previousHits = showVehicleHits;
        const bool previousKnockout = vehicleKnockout;
        const bool previousVehicles = enableVehicles;
        const int previousMode = mode;
        bool knockout = (GetAsyncKeyState(VK_F23) & 0x8000) != 0;
        maskSequence.tick(GetTickCount64(), knockout && !wasKnockout);
        wasKnockout = knockout;
        if (maskSequence.active)
            return;
        bool vehicles = (GetAsyncKeyState(VK_F21) & 0x8000) != 0;
        if (vehicles && !wasVehicles)
            enableVehicles = !enableVehicles;
        wasVehicles = vehicles;
        bool key = (GetAsyncKeyState(VK_F22) & 0x8000) != 0;
        if (key && !wasMode)
            mode = (mode + 1) % int(std::size(presets));
        if (!dynamicEnabled() || mode == off) {
            showVehicleHits = false;
            vehicleKnockout = false;
        }
        if (advance)
            deduplicate = !deduplicate;
        if (!announced || advance)
            log::get()->info("DXR lab: dynamic deduplication {}", deduplicate ? "on" : "off");
        // F20 highlights all enabled dynamic classes without changing F21.
        bool hits = (GetAsyncKeyState(VK_F20) & 0x8000) != 0;
        if (hits && !wasHits) {
            showVehicleHits = !showVehicleHits;
            if (showVehicleHits) {
                if (!dynamicEnabled())
                    enableVehicles = true;
                if (mode == off)
                    mode = soft;
            }
        }
        wasHits = hits;
        if (!announced || enableVehicles != previousVehicles || vehicleKnockout != previousKnockout ||
            mode != previousMode)
            log::get()->info("DXR lab: vehicle shadows {}", !enableVehicles || mode == off ? "native" :
                             vehicleKnockout ? "knockout (captured casters removed)" : "DXR replacement");
        if (!announced || showVehicleHits != previousHits)
            log::get()->info("DXR lab: dynamic hit overlay {}", showVehicleHits ? "magenta" : "off");
        if (!announced || mode != previousMode) {
            announced = true;
            log::get()->info("DXR lab: mode {} ({})", mode, mode_name(mode));
        }
        wasMode = key;
    }
} // namespace dxr_lab
