#pragma once
#include <array>
#include <d3d11.h>
#include <format>
#include <string>
#include <wrl/client.h>

#include "logger.hpp"

namespace dxr_lab {
    class GpuTiming {
        using Query = Microsoft::WRL::ComPtr<ID3D11Query>;

        struct Sample {
            Query                disjoint;
            std::array<Query, 7> stamps; // Frame start, marks 0..4, next resolve.
            unsigned             written {};
            int                  mode {};
            UINT                 vertices {};
            bool                 dedup {}, overlay {}, knockout {};
            bool                 pending {};

            bool create(ID3D11DeviceContext *ctx) {
                Microsoft::WRL::ComPtr<ID3D11Device> device;
                ctx->GetDevice(&device);
                D3D11_QUERY_DESC desc {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
                if (!device || FAILED(device->CreateQuery(&desc, &disjoint)))
                    return false;
                desc.Query = D3D11_QUERY_TIMESTAMP;
                for (auto &stamp : stamps)
                    if (FAILED(device->CreateQuery(&desc, &stamp)))
                        return false;
                return true;
            }

            void stamp(ID3D11DeviceContext *ctx, unsigned i) {
                if (!(written & (1u << i))) {
                    ctx->End(stamps[i].Get());
                    written |= 1u << i;
                }
            }

            void resolve(ID3D11DeviceContext *ctx) {
                // Leave unfinished queries alone until the ring comes around again.
                auto read = [&](ID3D11Query *query, auto &value) {
                    HRESULT hr = ctx->GetData(query, &value, sizeof(value),
                                              D3D11_ASYNC_GETDATA_DONOTFLUSH);
                    pending = hr == S_FALSE;
                    return hr == S_OK;
                };
                D3D11_QUERY_DATA_TIMESTAMP_DISJOINT clock {};
                if (!read(disjoint.Get(), clock) || clock.Disjoint || !clock.Frequency)
                    return;
                std::array<UINT64, 7> ticks {};
                for (unsigned i = 0; i < ticks.size(); ++i)
                    if ((written & (1u << i)) && !read(stamps[i].Get(), ticks[i]))
                        return;

                // Spans include intervening game rendering, not just patch overhead.
                std::string spans;
                auto interval = [&](unsigned a, unsigned b, const char *label) {
                    if ((written & (1u << a)) && (written & (1u << b)) && ticks[b] >= ticks[a])
                        spans += std::format(" {}={:.3f}ms", label,
                                             double(ticks[b] - ticks[a]) * 1000.0 /
                                                 double(clock.Frequency));
                };
                interval(0, 6, "frame");
                interval(0, 1, "start_to_first_caster");
                interval(1, 3, "first_caster_to_producer");
                interval(3, 4, "producer_to_probe");
                interval(4, 5, "probe_copy_bridge_dispatch");
                interval(5, 6, "dispatch_end_to_resolve");
                if (!spans.empty())
                    log::get()->info("DXR lab: GPU mode={}{} vehicle_vertices={} dedup={} overlay={} knockout={}",
                                     mode, spans, vertices, dedup, overlay, knockout);
            }
        };

        std::array<Sample, 3> ring {};
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
        unsigned              slot {}, skip {};
        bool                  active {}, disabled {};

      public:
        void begin(ID3D11DeviceContext *ctx, int mode) noexcept {
            if (!ctx || disabled || active)
                return;
            if (skip) {
                --skip;
                return;
            }
            skip = 14;
            if (ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
                return;
            if (context.Get() != ctx) {
                ring    = {};
                context = ctx;
            }
            slot = (slot + 1) % unsigned(ring.size());
            auto &sample = ring[slot];
            try {
                if (sample.pending)
                    sample.resolve(ctx);
                if (sample.pending)
                    return;
                if (!sample.disjoint && !sample.create(ctx)) {
                    disabled = true;
                    return;
                }
                sample.mode    = mode;
                sample.vertices = 0;
                sample.dedup = sample.overlay = sample.knockout = false;
                sample.written = 0;
                ctx->Begin(sample.disjoint.Get());
                sample.stamp(ctx, 0);
                active = true;
            } catch (...) {
                disabled = true;
            }
        }

        void mark(ID3D11DeviceContext *ctx, unsigned index) noexcept {
            // The filter uses the same immediate context via ID3D11DeviceContext1.
            if (active && ctx && index < 5)
                ring[slot].stamp(context.Get(), index + 1);
        }

        void vehicleWork(UINT vertices, bool dedup, bool overlay, bool knockout) noexcept {
            if (active) {
                ring[slot].vertices = vertices;
                ring[slot].dedup = dedup;
                ring[slot].overlay = overlay;
                ring[slot].knockout = knockout;
            }
        }

        void finish() noexcept {
            if (!active)
                return;
            auto *ctx = context.Get();
            auto &sample = ring[slot];
            sample.stamp(ctx, 6);
            ctx->End(sample.disjoint.Get());
            sample.pending = true;
            active         = false;
        }
    };
} // namespace dxr_lab
