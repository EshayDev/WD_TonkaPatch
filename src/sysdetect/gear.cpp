#include "sysdetect/gear.hpp"

#include <cstring>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <intrin.h>
#include <memory>
#include <mutex>
#include <vector>

#include <Windows.h>
#include <dxgi.h>

namespace sysdetect {
    namespace {
        // Bounded copy that always terminates; the destinations start zeroed.
        template<std::size_t N>
        void copy_str(char (&dst)[N], const char *src) {
            const auto len = std::min(std::strlen(src), N - 1);
            std::memcpy(dst, src, len);
            dst[len] = 0;
        }

        // ---- vtables ------------------------------------------------------------
        //
        // Each vtable is a constexpr struct of typed function pointers, laid out
        // exactly like the array of slots the game indexes. The objects' vtbl
        // fields are pointed at them when the objects are built. x64 has a single
        // calling convention, so `this` simply arrives as the first argument.

        // MSVC's scalar deleting destructor. The game never destroys these objects
        // (they belong to the DLL), so it does nothing.
        auto dtor(void *self, unsigned /*flags*/) -> void * {
            return self;
        }

        template<typename T>
        auto vtbl_of(const T &table) -> VTable {
            return reinterpret_cast<VTable>(&table);
        }

        struct DisplayModeVtbl {
            void *(*dtor)(void *, unsigned);
        };
        constexpr DisplayModeVtbl display_mode_vtbl {&dtor};

        auto cpu_get_name(GearCPU *self) -> const char * {
            return self->name;
        }
        struct CpuVtbl {
            void *(*dtor)(void *, unsigned);
            const char *(*get_name)(GearCPU *);
        };
        constexpr CpuVtbl cpu_vtbl {&dtor, &cpu_get_name};

        auto disk_letter(GearDisk *self) -> const char * {
            return self->letter;
        }
        auto disk_device_id(GearDisk * /*self*/) -> const char * {
            return "Unknown";
        }
        auto disk_file_system(GearDisk *self) -> const char * {
            return self->file_system;
        }
        struct DiskVtbl {
            void *(*dtor)(void *, unsigned);
            const char *(*get_drive_letter)(GearDisk *);
            const char *(*get_device_id)(GearDisk *);
            const char *(*get_file_system)(GearDisk *);
        };
        constexpr DiskVtbl disk_vtbl {&dtor, &disk_letter, &disk_device_id, &disk_file_system};

        auto disks_get(GearLogicalDisks *self, std::uint32_t index) -> GearDisk *;
        struct LogicalDisksVtbl {
            void *(*dtor)(void *, unsigned);
            GearDisk *(*get_disk)(GearLogicalDisks *, std::uint32_t);
        };
        constexpr LogicalDisksVtbl logical_disks_vtbl {&dtor, &disks_get};

        auto output_get_mode(GearOutput *self, std::uint32_t index) -> DisplayMode * {
            return index < self->mode_count ? &self->modes[index] : nullptr;
        }
        struct OutputVtbl {
            void *(*dtor)(void *, unsigned);
            DisplayMode *(*get_available_display_mode)(GearOutput *, std::uint32_t);
        };
        constexpr OutputVtbl output_vtbl {&dtor, &output_get_mode};

        // One multisampling entry (4x, quality 1), as the community replacement had.
        constinit MultiSampling g_multisampling {.type = 2, .quality_level = 1};

        auto adapter_get_name(GearDisplayAdapter *self) -> const char * {
            return self->name;
        }
        auto adapter_get_multisampling(GearDisplayAdapter * /*self*/, std::uint32_t index)
            -> MultiSampling * {
            return index == 0 ? &g_multisampling : nullptr;
        }
        auto adapter_get_output(GearDisplayAdapter *self, std::uint32_t index) -> GearOutput * {
            return index < self->output_count ? &self->outputs[index] : nullptr;
        }
        struct AdapterVtbl {
            void *(*dtor)(void *, unsigned);
            const char *(*get_name)(GearDisplayAdapter *);
            MultiSampling *(*get_multisampling)(GearDisplayAdapter *, std::uint32_t);
            GearOutput *(*get_output)(GearDisplayAdapter *, std::uint32_t);
        };
        constexpr AdapterVtbl adapter_vtbl {
            &dtor, &adapter_get_name, &adapter_get_multisampling, &adapter_get_output};

        auto graphics_get_adapter(GearGraphics *self, std::uint32_t index) -> GearDisplayAdapter * {
            return index < self->adapter_count ? &self->adapters[index] : nullptr;
        }
        auto graphics_screen_count(GearGraphics * /*self*/) -> std::uint32_t {
            return static_cast<std::uint32_t>(GetSystemMetrics(SM_CMONITORS));
        }
        void graphics_primary_resolution(GearGraphics * /*self*/,
                                         std::uint32_t *x,
                                         std::uint32_t *y);
        struct GraphicsVtbl {
            void *(*dtor)(void *, unsigned);
            GearDisplayAdapter *(*get_display_adapter)(GearGraphics *, std::uint32_t);
            std::uint32_t (*get_number_of_screens)(GearGraphics *);
            void (*get_primary_screen_resolution)(GearGraphics *, std::uint32_t *, std::uint32_t *);
        };
        constexpr GraphicsVtbl graphics_vtbl {
            &dtor, &graphics_get_adapter, &graphics_screen_count, &graphics_primary_resolution};

        auto hw_cpu(GearHardware *) -> GearCPU *;
        auto hw_disks(GearHardware *) -> GearLogicalDisks *;
        auto hw_memory(GearHardware *) -> GearMemory *;
        auto hw_network(GearHardware *) -> GearNetwork *;
        auto hw_os(GearHardware *) -> GearOS *;
        auto hw_graphics(GearHardware *) -> GearGraphics *;
        auto hw_audio(GearHardware *) -> GearAudio *;
        struct HardwareVtbl {
            void *(*dtor)(void *, unsigned);
            GearCPU *(*get_cpu)(GearHardware *);
            GearLogicalDisks *(*get_logical_disks)(GearHardware *);
            GearMemory *(*get_memory)(GearHardware *);
            GearNetwork *(*get_network)(GearHardware *);
            GearOS *(*get_os)(GearHardware *);
            GearGraphics *(*get_graphics)(GearHardware *);
            GearAudio *(*get_audio)(GearHardware *);
        };
        constexpr HardwareVtbl hardware_vtbl {
            &dtor, &hw_cpu, &hw_disks, &hw_memory, &hw_network, &hw_os, &hw_graphics, &hw_audio};

        // Kind 0 is the CPU score, 1 the GPU score. The CPU score is the community
        // replacement's value, above the game's top tier (1500); the original ran a
        // benchmark for it. The GPU score comes with confidence 0, which makes the
        // game fall back to its own adapter tiering instead of the score thresholds.
        auto score_get(GearScore   *self,
                       std::int32_t kind,
                       std::int32_t /*version*/,
                       float *confidence) -> float {
            if (kind == 0 || kind == 1) {
                if (confidence != nullptr) {
                    *confidence = self->confidence[kind];
                }
                return self->score[kind];
            }
            if (confidence != nullptr) {
                *confidence = 0.0F;
            }
            return 0.0F;
        }
        void score_compute(GearScore * /*self*/, std::int32_t /*kind*/) {}
        struct ScoreVtbl {
            void *(*dtor)(void *, unsigned);
            float (*get_score)(GearScore *, std::int32_t, std::int32_t, float *);
            void (*compute)(GearScore *, std::int32_t);
        };
        constexpr ScoreVtbl score_vtbl {&dtor, &score_get, &score_compute};

        // ---- state ----------------------------------------------------------------

        struct State {
            GearHardware     hardware;
            GearCPU          cpu;
            GearLogicalDisks disks;
            GearDisk         disk;
            GearMemory       memory;
            GearNetwork      network;
            GearOS           os;
            GearGraphics     graphics;
            GearAudio        audio;
        };

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
#pragma clang diagnostic ignored "-Wglobal-constructors"
        // Zero-initialised storage; everything is filled once, on first request.
        constinit State     g_state {};
        constinit GearScore g_score {};
        std::once_flag      g_hardware_once;
        std::once_flag      g_score_once;
#pragma clang diagnostic pop
        constinit std::atomic<bool> g_built {false};

        auto disks_get(GearLogicalDisks * /*self*/, std::uint32_t index) -> GearDisk * {
            return index == 0 ? &g_state.disk : nullptr;
        }
        auto hw_cpu(GearHardware *) -> GearCPU * {
            return &g_state.cpu;
        }
        auto hw_disks(GearHardware *) -> GearLogicalDisks * {
            return &g_state.disks;
        }
        auto hw_memory(GearHardware *) -> GearMemory * {
            return &g_state.memory;
        }
        auto hw_network(GearHardware *) -> GearNetwork * {
            return &g_state.network;
        }
        auto hw_os(GearHardware *) -> GearOS * {
            return &g_state.os;
        }
        auto hw_graphics(GearHardware *) -> GearGraphics * {
            return &g_state.graphics;
        }
        auto hw_audio(GearHardware *) -> GearAudio * {
            return &g_state.audio;
        }

        // ---- CPU --------------------------------------------------------------------

        auto cpuid(int leaf) -> std::array<int, 4> {
            std::array<int, 4> r {};
            __cpuid(r.data(), leaf);
            return r;
        }

        // Vendor codes of the original (Gear::SystemDetection::CPU).
        auto vendor_code(const char *vendor) -> std::int32_t {
            struct Entry {
                const char  *id;
                std::int32_t code;
            };
            static constexpr Entry table[] = {
                {"GenuineIntel", 4},
                {"AuthenticAMD", 1},
                {"UMC UMC UMC ", 10},
                {"CyrixInstead", 3},
                {"NexGenDriven", 7},
                {"CentaurHauls", 2},
                {"RiseRiseRise", 8},
                {"GenuineTMx86", 5},
                {"Geode by NSC", 6},
            };
            for (const auto &e : table) {
                if (std::memcmp(vendor, e.id, 12) == 0) {
                    return e.code;
                }
            }
            return 0;
        }

        void build_cpu(GearCPU &cpu) {
            cpu.vtbl = vtbl_of(cpu_vtbl);

            const auto leaf0 = cpuid(0);
            char       vendor[12];
            std::memcpy(vendor + 0, &leaf0[1], 4); // ebx
            std::memcpy(vendor + 4, &leaf0[3], 4); // edx
            std::memcpy(vendor + 8, &leaf0[2], 4); // ecx
            cpu.vendor = vendor_code(vendor);

            const auto leaf1 = cpuid(1);
            const auto ecx   = static_cast<unsigned>(leaf1[2]);
            const auto edx   = static_cast<unsigned>(leaf1[3]);
            cpu.isa          = (ecx & (1U << 20))   ? 8
                               : (ecx & (1U << 19)) ? 7
                               : (ecx & (1U << 9))  ? 6
                               : (ecx & 1U)         ? 5
                               : (edx & (1U << 26)) ? 4
                               : (edx & (1U << 25)) ? 3
                               : (edx & (1U << 23)) ? 2
                                                    : 1;

            // Brand string, leading spaces trimmed as the original does.
            char brand[49] {};
            if (static_cast<unsigned>(cpuid(static_cast<int>(0x80000000))[0]) >= 0x80000004U) {
                for (int i = 0; i < 3; ++i) {
                    const auto r = cpuid(static_cast<int>(0x80000002U + static_cast<unsigned>(i)));
                    std::memcpy(brand + (i * 16), r.data(), 16);
                }
            }
            const char *start = brand;
            while (*start == ' ') {
                ++start;
            }
            copy_str(cpu.name, *start != '\0' ? start : "Unknown CPU");

            DWORD mhz  = 0;
            DWORD size = sizeof(mhz);
            if (RegGetValueW(HKEY_LOCAL_MACHINE,
                             L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                             L"~MHz",
                             RRF_RT_REG_DWORD,
                             nullptr,
                             &mhz,
                             &size) == ERROR_SUCCESS) {
                cpu.clock_hz = static_cast<std::uint64_t>(mhz) * 1'000'000ULL;
            }

            DWORD len = 0;
            GetLogicalProcessorInformationEx(RelationAll, nullptr, &len);
            std::vector<std::byte> buf(len);
            auto *info = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(buf.data());
            if (len != 0 && GetLogicalProcessorInformationEx(RelationAll, info, &len)) {
                for (DWORD off = 0; off < len;) {
                    const auto *e =
                        reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(
                            buf.data() + off);
                    if (e->Relationship == RelationProcessorCore) {
                        ++cpu.cores;
                        for (WORD g = 0; g < e->Processor.GroupCount; ++g) {
                            cpu.logical_processors += static_cast<std::uint32_t>(
                                std::popcount(e->Processor.GroupMask[g].Mask));
                        }
                    } else if (e->Relationship == RelationProcessorPackage) {
                        ++cpu.packages;
                    }
                    off += e->Size;
                }
            }
            if (cpu.cores == 0) {
                SYSTEM_INFO si {};
                GetNativeSystemInfo(&si);
                cpu.logical_processors = si.dwNumberOfProcessors;
                cpu.cores              = si.dwNumberOfProcessors;
            }
            cpu.packages = std::max(cpu.packages, 1U);
        }

        // ---- graphics -----------------------------------------------------------------

        auto narrow(const wchar_t *src, char *dst, int size) -> void {
            if (WideCharToMultiByte(CP_ACP, 0, src, -1, dst, size, nullptr, nullptr) == 0) {
                dst[0] = '\0';
            }
        }

        void set_mode(DisplayMode &m, const DEVMODEW &dm) {
            m.vtbl           = vtbl_of(display_mode_vtbl);
            m.width          = dm.dmPelsWidth;
            m.height         = dm.dmPelsHeight;
            m.bits_per_pixel = dm.dmBitsPerPel;
            m.refresh_rate   = dm.dmDisplayFrequency;
        }

        // Every mode the display offers, deduplicated and sorted. `device` null
        // means the display the calling thread is on (the primary).
        void build_output(GearOutput &out, const wchar_t *device) {
            out.vtbl = vtbl_of(output_vtbl);

            struct Key {
                DWORD w, h, bpp, hz;
                auto  operator<=>(const Key &) const = default;
            };
            std::vector<Key> keys;
            DEVMODEW         dm {};
            dm.dmSize = sizeof(dm);
            for (DWORD i = 0; EnumDisplaySettingsW(device, i, &dm); ++i) {
                keys.push_back(
                    {dm.dmPelsWidth, dm.dmPelsHeight, dm.dmBitsPerPel, dm.dmDisplayFrequency});
            }
            std::ranges::sort(keys);
            const auto dup = std::ranges::unique(keys);
            keys.erase(dup.begin(), dup.end());
            if (keys.size() > max_modes) {
                keys.erase(keys.begin(),
                           keys.begin() + static_cast<std::ptrdiff_t>(keys.size() - max_modes));
            }

            out.mode_count = static_cast<std::uint32_t>(keys.size());
            out.modes      = new DisplayMode[std::max<std::size_t>(keys.size(), 1)] {};
            for (std::size_t i = 0; i < keys.size(); ++i) {
                auto &m          = out.modes[i];
                m.vtbl           = vtbl_of(display_mode_vtbl);
                m.width          = keys[i].w;
                m.height         = keys[i].h;
                m.bits_per_pixel = keys[i].bpp;
                m.refresh_rate   = keys[i].hz;
            }
        }

        void init_adapter(GearDisplayAdapter &a) {
            a.vtbl         = vtbl_of(adapter_vtbl);
            a.last_version = 4; // DX11
            a.linked_gpu   = 1;
            DEVMODEW dm {};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) {
                set_mode(a.current_mode, dm);
            } else {
                a.current_mode.vtbl = vtbl_of(display_mode_vtbl);
            }
        }

        // Adapters as DXGI lists them, software rasterisers skipped. An adapter
        // without outputs (the render GPU of a hybrid laptop) gets the primary
        // display's modes, so the game's resolution list is never empty.
        void build_graphics(GearGraphics &g) {
            g.vtbl               = vtbl_of(graphics_vtbl);
            g.directx_major      = 11;
            g.directx_minor      = 0;
            g.flag               = true;
            g.shader_model_major = 5;
            g.shader_model_minor = 0;

            IDXGIFactory1 *factory = nullptr;
            if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                             reinterpret_cast<void **>(&factory)))) {
                IDXGIAdapter1 *adapter = nullptr;
                for (UINT i = 0; g.adapter_count < max_adapters &&
                                 factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND;
                     ++i) {
                    DXGI_ADAPTER_DESC1 desc {};
                    adapter->GetDesc1(&desc);
                    if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
                        (desc.VendorId == 0x1414 && desc.DeviceId == 0x8C)) {
                        adapter->Release();
                        continue;
                    }
                    auto &a = g.adapters[g.adapter_count++];
                    init_adapter(a);
                    a.vendor_id    = static_cast<std::int32_t>(desc.VendorId);
                    a.device_id    = desc.DeviceId;
                    a.memory_bytes = desc.DedicatedVideoMemory;
                    narrow(desc.Description, a.name, static_cast<int>(sizeof(a.name)));

                    IDXGIOutput *output = nullptr;
                    for (UINT o = 0; a.output_count < max_outputs &&
                                     adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND;
                         ++o) {
                        DXGI_OUTPUT_DESC od {};
                        output->GetDesc(&od);
                        output->Release();
                        build_output(a.outputs[a.output_count++], od.DeviceName);
                    }
                    if (a.output_count == 0) {
                        build_output(a.outputs[a.output_count++], nullptr);
                    }
                    adapter->Release();
                }
                factory->Release();
            }

            if (g.adapter_count == 0) {
                auto &a = g.adapters[g.adapter_count++];
                init_adapter(a);
                copy_str(a.name, "Unknown");
                build_output(a.outputs[a.output_count++], nullptr);
            }
        }

        void graphics_primary_resolution(GearGraphics * /*self*/,
                                         std::uint32_t *x,
                                         std::uint32_t *y) {
            DEVMODEW dm {};
            dm.dmSize = sizeof(dm);
            if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) {
                dm.dmPelsWidth  = static_cast<DWORD>(GetSystemMetrics(SM_CXSCREEN));
                dm.dmPelsHeight = static_cast<DWORD>(GetSystemMetrics(SM_CYSCREEN));
            }
            if (x != nullptr) {
                *x = dm.dmPelsWidth;
            }
            if (y != nullptr) {
                *y = dm.dmPelsHeight;
            }
        }

        // ---- the rest -------------------------------------------------------------------

        void build_rest(State &s) {
            s.hardware.vtbl = vtbl_of(hardware_vtbl);
            s.disks.vtbl    = vtbl_of(logical_disks_vtbl);

            s.disk.vtbl = vtbl_of(disk_vtbl);
            copy_str(s.disk.letter, "C:");
            copy_str(s.disk.file_system, "NTFS");
            ULARGE_INTEGER avail {}, total {}, free {};
            if (GetDiskFreeSpaceExW(L"C:\\", &avail, &total, &free)) {
                s.disk.free_space  = free.QuadPart;
                s.disk.total_space = total.QuadPart;
                s.disk.used_space  = total.QuadPart - free.QuadPart;
            }

            MEMORYSTATUSEX ms {};
            ms.dwLength = sizeof(ms);
            if (GlobalMemoryStatusEx(&ms)) {
                s.memory.total_physical = ms.ullTotalPhys;
            }

            s.network.available = true;
            s.network.bandwidth = 1'000'000'000U;

            // 8 is what the original reports on Windows 8 and later: GetVersionExA
            // without a manifest stops at 6.2.
            s.os.windows_version = 8;
            s.os.service_pack    = 0;
            s.os.supports_64bit  = true;
            if (GetLocaleInfoA(LOCALE_USER_DEFAULT,
                               LOCALE_SISO3166CTRYNAME,
                               s.os.iso_region,
                               static_cast<int>(sizeof(s.os.iso_region))) == 0) {
                copy_str(s.os.iso_region, "US");
            }

            s.audio.available      = true;
            s.audio.description    = "Speakers";
            s.audio.hardware_id    = "Unknown";
            s.audio.driver_name    = "Unknown";
            s.audio.driver_version = "Unknown";
            s.audio.driver_date    = "Unknown";
        }
    } // namespace

    auto hardware_instance() -> GearHardware * {
        std::call_once(g_hardware_once, [] -> void {
            build_cpu(g_state.cpu);
            build_rest(g_state);
            build_graphics(g_state.graphics);
            g_built.store(true, std::memory_order_release);
        });
        return &g_state.hardware;
    }

    auto score_instance() -> GearScore * {
        std::call_once(g_score_once, [] -> void {
            g_score.vtbl          = vtbl_of(score_vtbl);
            g_score.score[0]      = 1891.25537F;
            g_score.confidence[0] = 1.0F;
            g_score.score[1]      = 0.0F;
            g_score.confidence[1] = 0.0F;
        });
        return &g_score;
    }

    auto summary() -> Summary {
        Summary out {};
        if (!g_built.load(std::memory_order_acquire)) {
            return out;
        }
        const auto &s          = g_state;
        out.cpu_name           = s.cpu.name;
        out.logical_processors = s.cpu.logical_processors;
        out.cores              = s.cpu.cores;
        out.ram_bytes          = s.memory.total_physical;
        out.adapters           = s.graphics.adapter_count;
        out.gpu_name           = s.graphics.adapters[0].name;
        out.vram_bytes         = s.graphics.adapters[0].memory_bytes;
        out.primary_modes      = s.graphics.adapters[0].outputs[0].mode_count;
        return out;
    }
} // namespace sysdetect

// The two exports the game resolves with GetProcAddress on the module that its
// LoadLibraryA("systemdetection64.dll") returned, which is this plugin (see
// early/system_detection.cpp).
// NOLINTBEGIN(misc-use-internal-linkage, modernize-use-trailing-return-type)
extern "C" __declspec(dllexport) sysdetect::GearHardware *GetHardwareInstance() {
    return sysdetect::hardware_instance();
}
extern "C" __declspec(dllexport) sysdetect::GearScore *GetScoreInstance() {
    return sysdetect::score_instance();
}
// NOLINTEND(misc-use-internal-linkage, modernize-use-trailing-return-type)
