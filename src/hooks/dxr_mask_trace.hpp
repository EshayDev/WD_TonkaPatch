#pragma once
#include "hooks/dxr_native.hpp"
#include <DirectXPackedVector.h>

namespace dxr_lab {
    // One frame per test step. Keep a spatial signature of each intermediate
    // result so a local change is distinguishable from a change elsewhere.
    struct MaskTrace {
        static constexpr UINT rows = 12;
        struct Sample {
            ComPtr<ID3D11Texture2D> staging;
            const char *label {};
            UINT width {}, stride {}, channel {}, serial {}, order {};
            bool pending {};
        };
        std::array<Sample, 32> queue {};
        ComPtr<ID3D11ShaderResourceView> white;
        ComPtr<ID3D11Resource> lastOutput;
        UINT lastChannel {};
        UINT captured {}, order {};
        bool recording {};

        void begin(ID3D11DeviceContext *ctx) {
            poll(ctx);
            lastOutput.Reset();
            recording = maskSequence.active && captured != maskSequence.serial &&
                        GetTickCount64() - maskSequence.since >= 1200;
            if (recording)
                order = 0;
        }

        void copy(ID3D11DeviceContext *ctx, ID3D11Resource *res, const char *label, UINT channel) {
            ComPtr<ID3D11Texture2D> tex;
            if (!res || FAILED(res->QueryInterface(IID_PPV_ARGS(&tex))))
                return;
            D3D11_TEXTURE2D_DESC d {};
            tex->GetDesc(&d);
            UINT stride = d.Format == DXGI_FORMAT_R16G16_FLOAT || d.Format == DXGI_FORMAT_R16G16_TYPELESS ? 2 :
                          d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                          d.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS ? 4 : 0;
            if (stride <= channel || d.SampleDesc.Count != 1 || d.Height < rows ||
                d.ArraySize != 1 || d.Width > 8192) {
                log::get()->info("DXR lab: trace {} unsupported {}x{} format {}", label,
                                 d.Width, d.Height, UINT(d.Format));
                return;
            }
            for (auto &s : queue) {
                if (s.pending)
                    continue;
                if (!s.staging || s.width != d.Width || s.stride != stride) {
                    ComPtr<ID3D11Device> dev;
                    ctx->GetDevice(&dev);
                    CD3D11_TEXTURE2D_DESC desc(d.Format, d.Width, rows, 1, 1, 0,
                                               D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
                    if (FAILED(dev->CreateTexture2D(&desc, nullptr, &s.staging)))
                        return;
                }
                s.width = d.Width;
                s.stride = stride;
                s.channel = channel;
                s.label = label;
                s.serial = maskSequence.serial;
                s.order = ++order;
                for (UINT i = 0; i < rows; ++i) {
                    UINT y = (2*i+1)*d.Height/(2*rows);
                    D3D11_BOX box {0,y,0,d.Width,y+1,1};
                    ctx->CopySubresourceRegion(s.staging.Get(),0,0,i,0,res,0,&box);
                }
                s.pending = true;
                return;
            }
        }

        void observe(ID3D11DeviceContext *ctx, ID3D11ShaderResourceView *view,
                     const char *label, UINT channel) {
            ComPtr<ID3D11Resource> res;
            if (view)
                view->GetResource(&res);
            copy(ctx,res.Get(),label,channel);
        }

        void output(ID3D11DeviceContext *ctx, bool producer) {
            ID3D11RenderTargetView *targets[2] {};
            ctx->OMGetRenderTargets(2,targets,nullptr);
            ComPtr<ID3D11Resource> res;
            if (auto *target = targets[producer ? 1 : 0])
                target->GetResource(&res);
            for (auto *target : targets)
                if (target) target->Release();
            lastOutput = res;
            lastChannel = producer ? 0 : blurChannel(ctx);
            if (res)
                copy(ctx,res.Get(),producer ? "producer" : "blur-out",lastChannel);
        }

        // A modded shader may not have a recognised reflection signature.
        // Follow the resource itself between tagged passes on the sampled frame.
        bool writesLast(ID3D11DeviceContext *ctx) const {
            if (!recording || !lastOutput || order >= queue.size() - 6)
                return false;
            ID3D11RenderTargetView *targets[2] {};
            ctx->OMGetRenderTargets(2, targets, nullptr);
            bool found = false;
            for (auto *target : targets) {
                if (!target) continue;
                ComPtr<ID3D11Resource> res;
                target->GetResource(&res);
                target->Release();
                found |= res == lastOutput;
            }
            return found;
        }

        static UINT blurChannel(ID3D11DeviceContext *ctx) {
            ComPtr<ID3D11RenderTargetView> target;
            ctx->OMGetRenderTargets(1,&target,nullptr);
            D3D11_RENDER_TARGET_VIEW_DESC d {};
            if (target) target->GetDesc(&d);
            return d.Format == DXGI_FORMAT_R16G16_FLOAT ? 0 :
                   d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 3 : UINT_MAX;
        }

        template<class Draw>
        bool blur(ID3D11DeviceContext *ctx, UINT slot, Draw draw) {
            const UINT channel = blurChannel(ctx);
            const bool replace = (channel == 0 && isolation == Isolation::firstBlur) ||
                                 (channel == 3 && isolation == Isolation::secondBlur);
            if (!recording && !replace)
                return false;
            ComPtr<ID3D11ShaderResourceView> input;
            ctx->PSGetShaderResources(slot,1,&input);
            if (!input || channel == UINT_MAX)
                return false;
            if (recording)
                observe(ctx,input.Get(),channel ? "blur2-in" : "blur1-in",0);
            if (replace && !white) {
                ComPtr<ID3D11Device> dev;
                ctx->GetDevice(&dev);
                const unsigned short pixel[] {0x3c00,0x3c00};
                D3D11_SUBRESOURCE_DATA data {pixel,4,0};
                CD3D11_TEXTURE2D_DESC d(DXGI_FORMAT_R16G16_FLOAT,1,1,1,1,
                                        D3D11_BIND_SHADER_RESOURCE,D3D11_USAGE_IMMUTABLE);
                ComPtr<ID3D11Texture2D> texture;
                if (SUCCEEDED(dev->CreateTexture2D(&d,&data,&texture)))
                    dev->CreateShaderResourceView(texture.Get(),nullptr,&white);
            }
            if (recording)
                log::get()->info("DXR lab: blur {} white input={}",channel ? 2 : 1,replace && white);
            if (replace && white) ctx->PSSetShaderResources(slot,1,white.GetAddressOf());
            draw();
            if (replace && white) ctx->PSSetShaderResources(slot,1,input.GetAddressOf());
            if (recording) output(ctx,false);
            return true;
        }

        void poll(ID3D11DeviceContext *ctx) {
            for (auto &s : queue) {
                if (!s.pending) continue;
                D3D11_MAPPED_SUBRESOURCE mapped {};
                HRESULT hr = ctx->Map(s.staging.Get(),0,D3D11_MAP_READ,D3D11_MAP_FLAG_DO_NOT_WAIT,&mapped);
                if (hr == DXGI_ERROR_WAS_STILL_DRAWING) continue;
                s.pending = false;
                if (FAILED(hr)) continue;
                UINT zeros = 0, ones = 0, hash = 2166136261u;
                double sum = 0;
                // 64 horizontal bins per row, dark to light.
                char signature[rows*64+1] {};
                for (UINT y=0; y<rows; ++y) {
                    auto *p = reinterpret_cast<const unsigned short *>(
                        static_cast<const unsigned char *>(mapped.pData)+mapped.RowPitch*y);
                    for (UINT k=0; k<64; ++k) {
                        UINT dark = 0, start = k*s.width/64, end = (k+1)*s.width/64;
                        for (UINT x=start; x<end; ++x) {
                            auto bits = p[x*s.stride+s.channel];
                            hash = (hash ^ bits)*16777619u;
                            zeros += bits == 0;
                            ones += bits == 0x3c00;
                            dark += bits < 0x3800;
                            sum += DirectX::PackedVector::XMConvertHalfToFloat(bits);
                        }
                        signature[y*64+k] = "0123456789abcdef"[15*dark/(std::max)(1u,end-start)];
                    }
                }
                ctx->Unmap(s.staging.Get(),0);
                log::get()->info("DXR lab: trace {}.{} {} zeros={} ones={} total={} mean={:.5f} hash={:08x} bins={}",
                                 s.serial,s.order,s.label,zeros,ones,s.width*rows,sum/(s.width*rows),hash,signature);
            }
        }
    };
}
