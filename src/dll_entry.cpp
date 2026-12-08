#include <Windows.h>

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID);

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
