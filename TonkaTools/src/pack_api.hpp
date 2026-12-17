#pragma once
#include <cstdint>
#include "gameplay_api.hpp"

// V1: synchronous calls, no CRT objects cross the DLL boundary. Pointers are
// borrowed until return. read() data expires on the next read. emit() copies.
struct PackHostV1 {
    const wchar_t *ini, *data, *manifest;
    const char *id, *version, *section;
    bool game;
    void *context;
    int (*read)(void *, const char *, const std::uint8_t **, std::uint32_t *); // 1 found, 0 absent, -1 error
    bool (*emit)(void *, std::uint32_t, const std::uint8_t *, std::uint32_t);
    void (*log)(const char *);
    // Optional extensions. Gameplay registration is only available during finish.
    SubscribeGameplay subscribe;
    int (*stock)(void *, const char *, const std::uint8_t **, std::uint32_t *);
};
enum class PackPhase : unsigned { prepare, build, finish };
using PackEntry = bool (*)(PackPhase, const PackHostV1 *);
