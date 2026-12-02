#include "hooks/buffer_stats.hpp"

#include <cstdint>

#include <algorithm>
#include <array>
#include <atomic>
#include <format>
#include <limits>
#include <string>
#include <vector>

#include <Windows.h>

#include "logger.hpp"

namespace hooks::frame_stats::buffers {
    namespace {
        struct Key {
            std::uintptr_t caller {};
            UINT           usage {}, bind {}, cpu {}, misc {}, stride {};
            bool           initial_data {};
            auto           operator==(const Key &) const -> bool = default;
        };
        struct Slot {
            // 0 empty, 1 being published, 2 immutable key is ready.
            std::atomic<unsigned>      state {0};
            Key                        key;
            std::atomic<std::uint64_t> count {0}, bytes {0};
            std::atomic<std::int64_t>  ticks {0};
            std::atomic<UINT>          minimum {std::numeric_limits<UINT>::max()}, maximum {0};
        };
        // Bounded storage, no allocation or mutex on the resource-creation path.
        std::array<Slot, 128>      g_slots;
        std::atomic<std::uint64_t> g_dropped {0};

        auto hash(const Key &key) -> std::size_t {
            std::size_t value = key.caller;
            for (const auto part : {key.usage,
                                    key.bind,
                                    key.cpu,
                                    key.misc,
                                    key.stride,
                                    static_cast<UINT>(key.initial_data)}) {
                value ^= part + std::size_t {0x9E3779B9} + (value << 6) + (value >> 2);
            }
            return value;
        }

        void accumulate(Slot &slot, UINT size, std::int64_t ticks) {
            slot.count.fetch_add(1, std::memory_order_relaxed);
            slot.bytes.fetch_add(size, std::memory_order_relaxed);
            slot.ticks.fetch_add(ticks, std::memory_order_relaxed);
            auto old = slot.minimum.load(std::memory_order_relaxed);
            while (size < old &&
                   !slot.minimum.compare_exchange_weak(old, size, std::memory_order_relaxed)) {
            }
            old = slot.maximum.load(std::memory_order_relaxed);
            while (size > old &&
                   !slot.maximum.compare_exchange_weak(old, size, std::memory_order_relaxed)) {
            }
        }

        auto caller_name(std::uintptr_t address) -> std::string {
            HMODULE module = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(address),
                                    &module)) {
                return std::format("0x{:X}", address);
            }
            std::array<char, MAX_PATH> path {};
            GetModuleFileNameA(module, path.data(), static_cast<DWORD>(path.size()));
            const std::string full(path.data());
            return std::format("{}+0x{:X}",
                               full.substr(full.find_last_of("\\/") + 1),
                               address - reinterpret_cast<std::uintptr_t>(module));
        }
    } // namespace

    void
        record(const D3D11_BUFFER_DESC &desc, bool initial_data, void *caller, std::int64_t ticks) {
        const Key  key {reinterpret_cast<std::uintptr_t>(caller),
                        static_cast<UINT>(desc.Usage),
                        desc.BindFlags,
                        desc.CPUAccessFlags,
                        desc.MiscFlags,
                        desc.StructureByteStride,
                        initial_data};
        const auto first = hash(key) % g_slots.size();
        for (std::size_t i = 0; i < g_slots.size(); ++i) {
            auto &slot  = g_slots[(first + i) % g_slots.size()];
            auto  state = slot.state.load(std::memory_order_acquire);
            if (state == 0 &&
                slot.state.compare_exchange_strong(state, 1, std::memory_order_acquire)) {
                slot.key = key;
                slot.state.store(2, std::memory_order_release);
                accumulate(slot, desc.ByteWidth, ticks);
                return;
            }
            if (state == 1) {
                break; // Never wait for another worker; skip this diagnostic sample.
            }
            if (state == 2 && slot.key == key) {
                accumulate(slot, desc.ByteWidth, ticks);
                return;
            }
        }
        g_dropped.fetch_add(1, std::memory_order_relaxed);
    }

    void summary(double tick_ms) {
        struct Row {
            Key           key;
            std::uint64_t count, bytes;
            std::int64_t  ticks;
            UINT          minimum, maximum;
        };
        std::vector<Row> rows;
        for (auto &slot : g_slots) {
            if (slot.state.load(std::memory_order_acquire) != 2) {
                continue;
            }
            const auto count = slot.count.exchange(0, std::memory_order_relaxed);
            const auto bytes = slot.bytes.exchange(0, std::memory_order_relaxed);
            const auto ticks = slot.ticks.exchange(0, std::memory_order_relaxed);
            const auto minimum =
                slot.minimum.exchange(std::numeric_limits<UINT>::max(), std::memory_order_relaxed);
            const auto maximum = slot.maximum.exchange(0, std::memory_order_relaxed);
            if (count != 0) {
                rows.push_back({slot.key, count, bytes, ticks, minimum, maximum});
            }
        }
        std::ranges::sort(rows, [](const Row &a, const Row &b) { return a.ticks > b.ticks; });
        for (std::size_t i = 0; i < std::min<std::size_t>(rows.size(), 12); ++i) {
            const auto &row = rows[i];
            log::get()->info(
                "FrameStats buffers: {}: {} creates, {:.2f} ms, {:.1f} MiB, size {}-{}, usage {}, bind 0x{:X}, cpu 0x{:X}, misc 0x{:X}, stride {}, initial data {}",
                caller_name(row.key.caller),
                row.count,
                row.ticks * tick_ms,
                static_cast<double>(row.bytes) / (1024 * 1024),
                row.minimum,
                row.maximum,
                row.key.usage,
                row.key.bind,
                row.key.cpu,
                row.key.misc,
                row.key.stride,
                row.key.initial_data ? "yes" : "no");
        }
        const auto dropped = g_dropped.exchange(0, std::memory_order_relaxed);
        if (dropped != 0) {
            log::get()->info("FrameStats buffers: {} samples omitted (table busy or full)",
                             dropped);
        }
    }
} // namespace hooks::frame_stats::buffers
