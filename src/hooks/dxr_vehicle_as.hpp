#pragma once
#include <algorithm>
#include <d3d11_1.h>
#include <utility>

#include "hooks/dxr_scene.hpp"

namespace dxr_lab {
    struct VehicleAS {
        // Four-way hair subdivision adds ~317k vertices in the plaza capture.
        static constexpr UINT width = 2048, height = 1152;
        static constexpr UINT maxVertices = width * height / 3 * 3;
        ComPtr<ID3D11UnorderedAccessView> upload;

        bool prepare(Scene &scene, ID3D11DeviceContext *ctx, D3D12_CPU_DESCRIPTOR_HANDLE slot) {
            if (top)
                return true;
            if (!scene.device)
                return false;
            try {
                // Keep temporary staging references out of the static scene.
                Scene allocator;
                allocator.device = scene.device;
                VehicleAS next;
                next.createTransfer(scene, ctx, slot);
                next.vertex = allocator.buffer(UINT64(maxVertices) * 12);
                D3D12_RAYTRACING_GEOMETRY_DESC geometry {};
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blas {}, tlas {};
                auto inputs = next.bottomInputs(geometry, maxVertices);
                scene.device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &blas);
                if (!blas.ResultDataMaxSizeInBytes)
                    return false;
                next.bottom = allocator.buffer(blas.ResultDataMaxSizeInBytes, nullptr, true);

                D3D12_RAYTRACING_INSTANCE_DESC desc {};
                desc.Transform[0][0] = desc.Transform[1][1] = desc.Transform[2][2] = 1.0f;
                desc.InstanceMask          = 16;
                desc.AccelerationStructure = next.bottom->GetGPUVirtualAddress();
                next.instance = allocator.buffer(sizeof(desc), &desc);
                inputs = next.topInputs();
                scene.device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &tlas);
                if (!tlas.ResultDataMaxSizeInBytes)
                    return false;
                next.top = allocator.buffer(tlas.ResultDataMaxSizeInBytes, nullptr, true);
                next.scratch = allocator.buffer((std::max)(blas.ScratchDataSizeInBytes,
                                                          tlas.ScratchDataSizeInBytes));
                *this = std::move(next);
                return true;
            } catch (HRESULT hr) {
                log::get()->warn("DXR lab: vehicle allocation failed ({:#x})", unsigned(hr));
                return false;
            } catch (...) {
                return false;
            }
        }

        D3D12_GPU_VIRTUAL_ADDRESS vertices() const {
            return vertex ? vertex->GetGPUVirtualAddress() : 0;
        }

        // The bridge's existing pair of fences orders the shared texture too.
        // D3D11 writes before the input signal and waits before the next frame.
        void transitionTransfer(List *list, bool reading) const {
            D3D12_RESOURCE_BARRIER b {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = transfer.Get();
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (!reading)
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            list->ResourceBarrier(1, &b);
        }

        D3D12_GPU_VIRTUAL_ADDRESS build(Scene &scene, List *list, UINT count) {
            if (!top || !list || !count || count > maxVertices || count % 3)
                return 0;

            D3D12_RESOURCE_BARRIER transition {};
            transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            transition.Transition.pResource   = vertex.Get();
            transition.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            transition.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            transition.Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            list->ResourceBarrier(1, &transition);

            D3D12_RAYTRACING_GEOMETRY_DESC geometry {};
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc {};
            desc.Inputs                           = bottomInputs(geometry, count);
            desc.DestAccelerationStructureData    = bottom->GetGPUVirtualAddress();
            desc.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
            list->BuildRaytracingAccelerationStructure(&desc, 0, nullptr);
            scene.barrier(list); // Order both BLAS consumption and scratch reuse.
            std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter);
            list->ResourceBarrier(1, &transition);

            desc.Inputs                        = topInputs();
            desc.DestAccelerationStructureData = top->GetGPUVirtualAddress();
            list->BuildRaytracingAccelerationStructure(&desc, 0, nullptr);
            scene.barrier(list);
            return desc.DestAccelerationStructureData;
        }

    private:
        Resource transfer, vertex, bottom, instance, top, scratch;

        void createTransfer(Scene &scene, ID3D11DeviceContext *ctx, D3D12_CPU_DESCRIPTOR_HANDLE slot) {
            ComPtr<ID3D11Device> base;
            ComPtr<ID3D11Device1> dev;
            ctx->GetDevice(&base);
            check(base.As(&dev));
            D3D12_HEAP_PROPERTIES heap {};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d {};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = width * 4;
            d.Height = height;
            d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
            d.Format = DXGI_FORMAT_R32_FLOAT;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            check(scene.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &d,
                                                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                        IID_PPV_ARGS(&transfer)));
            HANDLE handle {};
            check(scene.device->CreateSharedHandle(transfer.Get(), nullptr, GENERIC_ALL, nullptr, &handle));
            ComPtr<ID3D11Texture2D> shared;
            HRESULT hr = dev->OpenSharedResource1(handle, IID_PPV_ARGS(&shared));
            CloseHandle(handle);
            if (FAILED(hr))
                log::get()->warn("DXR lab: opening vehicle texture failed ({:#x})", unsigned(hr));
            check(hr);
            check(dev->CreateUnorderedAccessView(shared.Get(), nullptr, &upload));
            scene.device->CreateShaderResourceView(transfer.Get(), nullptr, slot);
        }

        using Inputs = D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS;
        Inputs bottomInputs(D3D12_RAYTRACING_GEOMETRY_DESC &geometry, UINT count) const {
            geometry.Type                   = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            geometry.Flags                  = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            geometry.Triangles.VertexCount  = count;
            geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            geometry.Triangles.VertexBuffer = {vertices(), 12};
            Inputs in {};
            in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
            in.NumDescs = 1;
            in.pGeometryDescs = &geometry;
            return in;
        }
        Inputs topInputs() const {
            Inputs in {};
            in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
            in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
            in.NumDescs = 1;
            in.InstanceDescs = instance->GetGPUVirtualAddress();
            return in;
        }
    };
} // namespace dxr_lab
