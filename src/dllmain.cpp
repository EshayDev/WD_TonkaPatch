#include <memory>
#include <thread>
#include <tuple>

#include <Windows.h>

#include "logger.hpp" // IWYU pragma: keep

#include "diagnostics/address_registry.hpp"
#include "diagnostics/crash_handler.hpp"
#include "diagnostics/crash_journal.hpp"
#include "diagnostics/unhandled_filter.hpp"
#include "init.hpp"
#include "mem/trampoline_pool.hpp"

namespace {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
#pragma clang diagnostic ignored "-Wglobal-constructors"
    // The init thread must never be joined from DllMain (see the detach path
    // below), and std::jthread joins in its destructor, so ownership is released
    // rather than destroyed at a point where joining would deadlock.
    std::unique_ptr<std::jthread> g_init_thread;
#pragma clang diagnostic pop
} // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage, modernize-use-trailing-return-type)
BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        diagnostics::register_plugin_module(hModule);
        diagnostics::install_veh();
        // Reserve nearby memory before engine startup claims space needed by
        // RIP-relative hook trampolines.
        mem::trampoline_pool::reserve_near_main_image();
        init::early(hModule);
        g_init_thread = std::make_unique<std::jthread>(
            [hModule](const std::stop_token &stop) -> void { init::run(hModule, stop); });
    } else if (reason == DLL_PROCESS_DETACH) {
        // Neither thread may be joined here. DllMain runs under the loader lock,
        // and both the init thread (LoadLibraryA for dbghelp) and the watcher
        // thread (spdlog, registry reload) can block on it, so joining deadlocks.
        // On process exit (lpReserved non-null) every other thread has already
        // been terminated, so a join could never complete at all.
        if (g_init_thread) {
            g_init_thread->request_stop();
            std::ignore = g_init_thread.release();
        }
        if (auto &watcher = init::watcher()) {
            watcher->stop();
            std::ignore = watcher.release();
        }

        // On process exit the OS reclaims everything, and the remaining calls all
        // touch state the terminated threads may have been holding locks over.
        // The journal write is the exception: it takes no lock of ours, and if a
        // terminated thread left the heap lock held, Windows ends the process
        // instead of waiting, which only loses the marker. A crash never reaches
        // this point, so this is what marks a normal exit as clean.
        if (lpReserved != nullptr) {
            diagnostics::crash_journal::write_session_clean();
            return TRUE;
        }

        diagnostics::crash_journal::write_session_clean();
        diagnostics::crash_journal::close();
        diagnostics::uninstall_unhandled_filter();
        diagnostics::uninstall_veh();
        log::shutdown();
    }
    return TRUE;
}

// The CRT's own entry point, which runs static constructors on attach and the
// atexit table (every static destructor) on detach.
extern "C" BOOL WINAPI _DllMainCRTStartup(HINSTANCE, DWORD, LPVOID);

// Linked as the DLL entry point (/ENTRY). On process exit the other threads
// have already been terminated, possibly while holding the heap lock or one of
// our mutexes, so running static destructors (logger sinks, hooks, registries)
// can hang or crash the game on quit. DllMain's exit path still runs; the CRT
// teardown is skipped and the OS reclaims the memory. A FreeLibrary unload
// (lpReserved == nullptr) goes through the CRT as normal.
// NOLINTNEXTLINE(misc-use-internal-linkage)
extern "C" auto WINAPI patch_dll_entry(HINSTANCE hModule, DWORD reason, LPVOID lpReserved) -> BOOL {
    if (reason == DLL_PROCESS_DETACH && lpReserved != nullptr) {
        return DllMain(hModule, reason, lpReserved);
    }
    return _DllMainCRTStartup(hModule, reason, lpReserved);
}
