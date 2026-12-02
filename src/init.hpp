#pragma once

#include <memory>
#include <stop_token>

#include <Windows.h>

#include "config/file_watcher.hpp"

namespace init {
    // Runs synchronously inside DllMain(DLL_PROCESS_ATTACH), before the game's
    // own startup code: arms the OS API hooks that must exist before the game
    // first queries them. Must not wait on other threads or load libraries.
    void early(HMODULE module);

    // Runs on its own thread: sets up logging, scans the patterns, installs
    // the hooks and starts the INI watcher.
    void run(HMODULE module, const std::stop_token &stop);

    auto watcher() -> std::unique_ptr<FileWatcher> &;
} // namespace init
