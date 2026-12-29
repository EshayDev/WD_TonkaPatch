// Shared acceleration structure builder. Caller owns failure policy and GPU lifetime.
#pragma once
#include <cmath>

#include <d3d12.h>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>
#include <wrl/client.h>

#include "hooks/fsr_sr.hpp"

namespace dxr_lab {
    using Microsoft::WRL::ComPtr;
    using Resource = ComPtr<ID3D12Resource>;
    using List     = ID3D12GraphicsCommandList4;

    inline void check(HRESULT result) {
        if (FAILED(result))
            throw result;
    }
    template<class T>
    void require(const T &value) {
        if (!value)
            throw std::runtime_error("Invalid DXR scene or unsupported device");
    }

    struct Scene {
        ComPtr<ID3D12Device5>                       device;
        ComPtr<ID3D12DescriptorHeap>                descriptors;
        ComPtr<ID3D12RootSignature>                 root;
        ComPtr<ID3D12PipelineState>                 pipeline;
        std::vector<Resource>                       bottom, staging;
        std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
        Resource                                    top;
        UINT                                        windowInstances = 0;
        UINT                                        streetInstances = 0;
        UINT64                                      bytes = 0;

        Resource buffer(UINT64 size, const void *data = nullptr, bool as = false) {
            D3D12_HEAP_PROPERTIES heap {};
            heap.Type = data ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d {};
            d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            d.Layout    = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            d.Width     = size;
            d.Height = d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
            if (!data)
                d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            Resource r;
            check(device->CreateCommittedResource(
                &heap,
                D3D12_HEAP_FLAG_NONE,
                &d,
                data ? D3D12_RESOURCE_STATE_GENERIC_READ
                : as ? D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE
                     : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                nullptr,
                IID_PPV_ARGS(&r)));
            if (data) {
                void *p;
                check(r->Map(0, nullptr, &p));
                memcpy(p, data, size);
                r->Unmap(0, nullptr);
            }
            if (!as)
                staging.push_back(r);
            else
                bytes += device->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
            return r;
        }
        Resource build(List *list, D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in) {
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO size {};
            device->GetRaytracingAccelerationStructurePrebuildInfo(&in, &size);
            require(size.ResultDataMaxSizeInBytes);
            Resource result = buffer(size.ResultDataMaxSizeInBytes, nullptr, true);
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC b {};
            b.Inputs                        = in;
            b.DestAccelerationStructureData = result->GetGPUVirtualAddress();
            b.ScratchAccelerationStructureData =
                buffer(size.ScratchDataSizeInBytes)->GetGPUVirtualAddress();
            list->BuildRaytracingAccelerationStructure(&b, 0, nullptr);
            return result;
        }
        void barrier(List *list) {
            D3D12_RESOURCE_BARRIER b {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            list->ResourceBarrier(1, &b);
        }
        void buildScene(const fsr_sr::Frame &f, List *list, const std::filesystem::path &path) {
            check(f.device->QueryInterface(IID_PPV_ARGS(&device)));
            D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts {};
            D3D12_FEATURE_DATA_SHADER_MODEL   sm {D3D_SHADER_MODEL_6_5};
            check(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts, sizeof(opts)));
            check(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)));
            require(opts.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1 &&
                    sm.HighestShaderModel >= D3D_SHADER_MODEL_6_5);
            require(std::filesystem::file_size(path) <= 128 * 1024 * 1024);
            std::ifstream pack(path, std::ios::binary);
            auto          word = [&]() {
                UINT n;
                require(pack.read((char *)&n, 4));
                return n;
            };
            require(word() == 0x31474457);
            UINT meshes = word();
            require(meshes && meshes <= 10000);
            for (UINT i = 0; i < meshes; ++i) {
                const UINT mask = word(), triangles = word(), n = word();
                require((mask == 1 || mask == 2 || mask == 4 || mask == 8) && triangles &&
                        triangles < 1000000 && n && n < 100000);
                if (mask == 4)
                    windowInstances += n;
                if (mask == 8)
                    streetInstances += n;
                require(instances.size() + n <= 200000);
                std::vector<float> data(9 * triangles);
                require(pack.read((char *)data.data(), data.size() * 4));
                for (float v : data)
                    require(std::isfinite(v) && std::abs(v) < 100000);
                D3D12_RAYTRACING_GEOMETRY_DESC geom {};
                geom.Type                   = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
                geom.Flags                  = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
                geom.Triangles.VertexCount  = triangles * 3;
                geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
                geom.Triangles.VertexBuffer = {
                    buffer(data.size() * 4, data.data())->GetGPUVirtualAddress(),
                    12};
                D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in {};
                in.Type     = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
                in.Flags    = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
                in.NumDescs = 1;
                in.pGeometryDescs = &geom;
                bottom.push_back(build(list, in));
                for (UINT k = 0; k < n; k++) {
                    D3D12_RAYTRACING_INSTANCE_DESC instance {};
                    require(pack.read((char *)instance.Transform, sizeof(instance.Transform)));
                    for (auto &row : instance.Transform)
                        for (float v : row)
                            require(std::isfinite(v) && std::abs(v) < 100000);
                    instance.InstanceID            = UINT(instances.size());
                    instance.InstanceMask          = mask;
                    instance.AccelerationStructure = bottom.back()->GetGPUVirtualAddress();
                    instances.push_back(instance);
                }
            }
            require(pack.peek() == EOF);
            barrier(list);
            populate(list, true);
        }
        void populate(List *list, bool includeBlock) {
            // The caller must retire previous GPU work before replacing a TLAS.
            std::vector<D3D12_RAYTRACING_INSTANCE_DESC> active;
            for (const auto &i : instances)
                if (includeBlock || i.InstanceMask == 1)
                    active.push_back(i);
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in {};
            in.Type     = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
            in.NumDescs = UINT(active.size());
            in.InstanceDescs =
                buffer(active.size() * sizeof(active[0]), active.data())->GetGPUVirtualAddress();
            top = build(list, in);
            barrier(list);
        }
    };
} // namespace dxr_lab
