#pragma once
#include <cstdint>

// Packs can subscribe to the same game-thread site without replacing each other's hook.
// All subscribers must agree on the site. The loader arms it after registration closes.
using GameplayTick = void (*)(std::uint64_t);
using SubscribeGameplay = bool (*)(std::uintptr_t, GameplayTick);
