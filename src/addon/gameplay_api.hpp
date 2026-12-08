#pragma once

#include <cstdint>

// Plain addresses and callbacks keep CRT-owned objects inside their own ASI.
struct TowerAddresses {
    std::uintptr_t local_context_call, entity_reference, item_count, map_event, marker_popup;
};
using TowerInit = bool (*)(const TowerAddresses &);
using GameplayTick = void (*)(std::uint64_t);
using RegisterTower = void (*)(TowerInit, GameplayTick);
