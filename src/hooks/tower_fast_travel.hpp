#pragma once

#include <filesystem>
#include <mini/ini.h>

namespace hooks::tower_fast_travel {
    void configure(const mINI::INIStructure &ini);
    void connect(const std::filesystem::path &core_path);
} // namespace hooks::tower_fast_travel
