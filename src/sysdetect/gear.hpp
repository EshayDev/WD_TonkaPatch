#pragma once

#include <cstddef>
#include <cstdint>

// In-process replacement for Ubisoft's systemdetection64.dll ("Gear::SystemDetection").
//
// Disrupt_b64.dll loads that DLL with LoadLibraryA and calls its two exports,
// GetHardwareInstance and GetScoreInstance, for objects it then only uses
// through their vtables and a few fields. The original fills those objects
// lazily with WMI queries, a D3D9 and an OpenGL context on a hidden window
// (the startup flicker), and a CPU benchmark, which is where launch time goes.
//
// The classes are laid out by hand (vtable pointer plus fields at fixed
// offsets) rather than with C++ virtuals, so the layout is exactly what the
// game reads, checked by static_assert. Offsets come from the original DLL's
// constructors (RTTI names Gear::SystemDetection::*) and the game's call sites.
namespace sysdetect {
    using VTable = const void *const *;

    struct DisplayMode {              // Gear::SystemDetection::DisplayMode, 24 bytes
        VTable        vtbl;           // [0] dtor
        std::uint32_t width;          // +0x08
        std::uint32_t height;         // +0x0C
        std::uint32_t bits_per_pixel; // +0x10
        std::uint32_t refresh_rate;   // +0x14
    };
    static_assert(sizeof(DisplayMode) == 0x18);
    static_assert(offsetof(DisplayMode, width) == 0x08);
    static_assert(offsetof(DisplayMode, refresh_rate) == 0x14);

    struct MultiSampling {
        std::int32_t  type;
        std::uint32_t quality_level;
    };

    struct GearCPU { // [0] dtor, [1] GetName
        VTable        vtbl;
        std::uint64_t clock_hz;           // +0x08, HKLM ...\CentralProcessor\0 ~MHz
        std::uint32_t logical_processors; // +0x10
        std::uint32_t cores;              // +0x14, default of -hwnbcores
        std::uint32_t packages;           // +0x18
        std::int32_t  vendor;             // +0x1C, 4 Intel, 1 AMD, 0 other
        std::int32_t  isa;                // +0x20, 1 none .. 8 SSE4.2
        char          name[52];           // own storage, read through GetName
    };
    static_assert(offsetof(GearCPU, clock_hz) == 0x08);
    static_assert(offsetof(GearCPU, cores) == 0x14);
    static_assert(offsetof(GearCPU, isa) == 0x20);

    struct GearMemory {
        std::int32_t  memory_type;    // +0x00
        std::uint64_t total_physical; // +0x08, bytes; picks the low/medium/high budget
        std::uint64_t clock_hz;       // +0x10
    };
    static_assert(offsetof(GearMemory, total_physical) == 0x08);

    struct GearNetwork {
        bool          available;
        std::uint32_t bandwidth;
    };

    struct GearOS {                    // 20 bytes in the original
        std::int32_t  windows_version; // +0x00
        std::uint32_t service_pack;    // +0x04
        bool          supports_64bit;  // +0x08
        char          iso_region[9];   // +0x09
    };
    static_assert(offsetof(GearOS, supports_64bit) == 0x08);

    struct GearDisk { // [0] dtor, [1] GetDriveLetter, [2] GetDeviceId, [3] GetFileSystem
        VTable        vtbl;
        std::uint64_t free_space;
        std::uint64_t used_space;
        std::uint64_t total_space;
        char          letter[4];
        char          file_system[16];
    };

    struct GearLogicalDisks { // [0] dtor, [1] GetDisk(i)
        VTable vtbl;
    };

    struct GearAudio {
        bool          available;
        const char   *description;
        const char   *hardware_id;
        std::uint32_t manufacturer_id;
        std::uint32_t product_id;
        const char   *driver_name;
        const char   *driver_version;
        const char   *driver_date;
    };

    inline constexpr std::size_t max_modes    = 512;
    inline constexpr std::size_t max_outputs  = 8;
    inline constexpr std::size_t max_adapters = 8;

    struct GearOutput { // [0] dtor, [1] GetAvailableDisplayMode(i)
        VTable        vtbl;
        std::uint32_t mode_count;
        DisplayMode  *modes; // heap array of mode_count
    };

    struct GearDisplayAdapter { // [0] dtor, [1] GetName, [2] GetMultiSampling(i), [3] GetOutput(i)
        VTable        vtbl;
        std::int32_t  last_version; // +0x08
        std::int32_t  vendor_id;    // +0x0C
        std::uint32_t device_id;    // +0x10
        std::uint32_t family;       // +0x14
        std::uint32_t model;        // +0x18
        std::uint32_t linked_gpu;   // +0x1C
        void         *caps;         // +0x20
        DisplayMode   current_mode; // +0x28
        std::uint64_t memory_bytes; // +0x40, dedicated VRAM, reported >> 20
        // own storage from here on
        std::uint32_t output_count;
        GearOutput    outputs[max_outputs];
        char          name[128];
    };
    static_assert(offsetof(GearDisplayAdapter, current_mode) == 0x28);
    static_assert(offsetof(GearDisplayAdapter, memory_bytes) == 0x40);

    struct GearGraphics { // [0] dtor, [1] GetDisplayAdapter(i), [2] GetNumberOfScreens, [3]
                          // GetPrimaryScreenResolution
        VTable        vtbl;
        std::uint32_t directx_major;      // +0x08, 11 on the original's DXGI path
        std::uint32_t directx_minor;      // +0x0C
        bool          flag;               // +0x10
        std::uint32_t shader_model_major; // +0x14, 5
        std::uint32_t shader_model_minor; // +0x18
        // own storage from here on
        std::uint32_t      adapter_count;
        GearDisplayAdapter adapters[max_adapters];
    };
    static_assert(offsetof(GearGraphics, shader_model_major) == 0x14);

    struct GearHardware { // [0] dtor, [1] GetCPU .. [7] GetAudio
        VTable vtbl;
    };

    struct GearScore { // [0] dtor, [1] GetScore(kind, version, confidence*), [2] Compute(kind)
        VTable vtbl;
        float  score[2];      // +0x08: 0 = CPU, 1 = GPU
        float  confidence[2]; // +0x10
    };
    static_assert(offsetof(GearScore, score) == 0x08);
    static_assert(offsetof(GearScore, confidence) == 0x10);

    auto hardware_instance() -> GearHardware *;
    auto score_instance() -> GearScore *;

    // What was detected, for the log. Valid after the first query of each part.
    struct Summary {
        const char   *cpu_name;
        std::uint32_t logical_processors;
        std::uint32_t cores;
        std::uint64_t ram_bytes;
        std::uint32_t adapters;
        const char   *gpu_name;
        std::uint64_t vram_bytes;
        std::uint32_t primary_modes;
    };
    auto summary() -> Summary;
} // namespace sysdetect
