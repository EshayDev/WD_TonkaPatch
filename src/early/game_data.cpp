#include <cstring>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <unordered_map>

#include <Windows.h>

#include <safetyhook/inline_hook.hpp>

#include "early/api_hook.hpp"
#include "early/game_data.hpp"
#include "gamedata/virtual_patch.hpp"
#include "plugin_info.hpp"
#include "resources/data_resources.hpp"

// Game-data edits without touching game files. The game reads data_win64\
// patch1.fat and patch1.dat with CreateFile, ReadFile (plain or overlapped),
// SetFilePointer(Ex), GetFileSizeEx and GetFileInformationByHandle; no file
// mapping, completion port or ReadFileEx is used (checked in Disrupt_b64).
// Those calls on the two patch1 handles see a virtual patch1: the real index
// with the edited entries moved past the end of the real .dat, where the
// edited resources are served from memory.
namespace early {
    namespace {
        enum class Kind : std::uint8_t { fat, dat };

        struct Tracked {
            Kind kind;
            bool overlapped;
        };

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
#pragma clang diagnostic ignored "-Wglobal-constructors"
        safetyhook::InlineHook g_create_w;
        safetyhook::InlineHook g_create_a;
        safetyhook::InlineHook g_read;
        safetyhook::InlineHook g_seek;
        safetyhook::InlineHook g_seek_ex;
        safetyhook::InlineHook g_size_ex;
        safetyhook::InlineHook g_info;
        safetyhook::InlineHook g_close;

        gamedata::BuildInput                 g_input;
        gamedata::VirtualPatch               g_patch;
        std::wstring                         g_fat_path;
        std::wstring                         g_dat_path;
        std::unordered_map<HANDLE, Tracked>  g_handles;
#pragma clang diagnostic pop

        SRWLOCK             g_lock       = SRWLOCK_INIT;
        SRWLOCK             g_dat_lock   = SRWLOCK_INIT;
        HANDLE              g_dat        = INVALID_HANDLE_VALUE; // private, synchronous
        HANDLE              g_built      = nullptr;              // manual-reset event
        std::atomic<bool>   g_ready {false};
        std::atomic<size_t> g_count {0};
        thread_local bool   t_bypass = false;

        // The build thread's own archive reads go straight to disk.
        struct Bypass {
            bool saved = t_bypass;
            Bypass() {
                t_bypass = true;
            }
            Bypass(const Bypass &)                     = delete;
            auto operator=(const Bypass &) -> Bypass & = delete;
            ~Bypass() {
                t_bypass = saved;
            }
        };

        void set_message(const std::string &text) {
            auto &msg = game_data_state().message;
            strncpy_s(msg, text.c_str(), _TRUNCATE);
        }

        auto full_path(const wchar_t *name) -> std::wstring {
            wchar_t    buffer[MAX_PATH * 2];
            const auto n = GetFullPathNameW(name, static_cast<DWORD>(std::size(buffer)), buffer, nullptr);
            if (n == 0 || n >= std::size(buffer)) {
                return {};
            }
            return {buffer, n};
        }

        auto same_path(const std::wstring &a, const std::wstring &b) -> bool {
            return !a.empty() &&
                   CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(),
                                        static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
        }

        // 0: not ours, 1: patch1.fat, 2: patch1.dat.
        auto classify(const wchar_t *name) -> int {
            if (name == nullptr) {
                return 0;
            }
            // Cheap filter before resolving the path: the name ends in "patch1.?at".
            const auto len = std::wcslen(name);
            if (len < 10 || CompareStringOrdinal(name + len - 10, 6, L"patch1", 6, TRUE) != CSTR_EQUAL) {
                return 0;
            }
            const auto full = full_path(name);
            return same_path(full, g_fat_path) ? 1 : same_path(full, g_dat_path) ? 2 : 0;
        }

        auto wait_for_build() -> bool {
            if (!g_ready.load(std::memory_order_acquire) && g_built != nullptr) {
                WaitForSingleObject(g_built, 120000);
            }
            return g_ready.load(std::memory_order_acquire);
        }

        void track(HANDLE h, int kind, DWORD flags) {
            if (h == INVALID_HANDLE_VALUE || kind == 0 || !g_ready.load(std::memory_order_acquire)) {
                return;
            }
            AcquireSRWLockExclusive(&g_lock);
            g_handles[h] = {kind == 1 ? Kind::fat : Kind::dat, (flags & FILE_FLAG_OVERLAPPED) != 0};
            g_count.store(g_handles.size(), std::memory_order_release);
            ReleaseSRWLockExclusive(&g_lock);
            game_data_state().opens.fetch_add(1, std::memory_order_relaxed);
        }

        auto lookup(HANDLE h, Tracked &out) -> bool {
            if (t_bypass || g_count.load(std::memory_order_acquire) == 0) {
                return false;
            }
            AcquireSRWLockShared(&g_lock);
            const auto it    = g_handles.find(h);
            const bool found = it != g_handles.end();
            if (found) {
                out = it->second;
            }
            ReleaseSRWLockShared(&g_lock);
            return found;
        }

        auto virtual_size(const Tracked &t) -> std::uint64_t {
            return t.kind == Kind::fat ? g_patch.fat.size() : g_patch.dat_size();
        }

        // Fills out[0, size) with virtual bytes from `pos`; false on a disk error.
        auto fill(const Tracked &t, std::uint64_t pos, std::uint8_t *out, std::uint64_t size) -> bool {
            if (t.kind == Kind::fat) {
                std::memcpy(out, g_patch.fat.data() + pos, size);
                return true;
            }
            const auto end = pos + size;
            if (pos < g_patch.dat_real) {
                const auto real = std::min(end, g_patch.dat_real) - pos;
                OVERLAPPED ov {};
                ov.Offset     = static_cast<DWORD>(pos);
                ov.OffsetHigh = static_cast<DWORD>(pos >> 32);
                DWORD got     = 0;
                AcquireSRWLockExclusive(&g_dat_lock);
                const bool ok = g_read.unsafe_call<BOOL>(g_dat, out, static_cast<DWORD>(real), &got, &ov) != FALSE;
                ReleaseSRWLockExclusive(&g_dat_lock);
                if (!ok || got != real) {
                    return false;
                }
                out += real;
                pos += real;
            }
            // Zero padding up to the sector-aligned tail, then the edited resources.
            while (pos < end) {
                if (pos < g_patch.tail_at) {
                    const auto n = std::min(end, g_patch.tail_at) - pos;
                    std::memset(out, 0, n);
                    out += n;
                    pos += n;
                } else {
                    const auto n = end - pos;
                    std::memcpy(out, g_patch.tail.data() + (pos - g_patch.tail_at), n);
                    out += n;
                    pos += n;
                }
            }
            return true;
        }

        auto WINAPI read_file(HANDLE h, LPVOID buffer, DWORD size, LPDWORD read, LPOVERLAPPED ov) -> BOOL {
            Tracked t {};
            if (!lookup(h, t)) {
                return g_read.unsafe_call<BOOL>(h, buffer, size, read, ov);
            }
            std::uint64_t pos = 0;
            if (ov != nullptr) {
                pos = ov->Offset | (std::uint64_t {ov->OffsetHigh} << 32);
            } else {
                LARGE_INTEGER zero {};
                LARGE_INTEGER current {};
                if (g_seek_ex.unsafe_call<BOOL>(h, zero, &current, FILE_CURRENT) == FALSE) {
                    return FALSE;
                }
                pos = static_cast<std::uint64_t>(current.QuadPart);
            }
            // Reads wholly inside the real patch1.dat stay the game's own.
            if (t.kind == Kind::dat && pos + size <= g_patch.dat_real) {
                return g_read.unsafe_call<BOOL>(h, buffer, size, read, ov);
            }
            const auto total = pos >= virtual_size(t) ? 0 : std::min<std::uint64_t>(size, virtual_size(t) - pos);
            if (total > 0 && !fill(t, pos, static_cast<std::uint8_t *>(buffer), total)) {
                SetLastError(ERROR_READ_FAULT);
                return FALSE;
            }
            game_data_state().served_reads.fetch_add(1, std::memory_order_relaxed);
            if (read != nullptr) {
                *read = static_cast<DWORD>(total);
            }
            if (ov != nullptr) {
                // Completed synchronously; GetOverlappedResult reads these fields.
                ov->Internal     = total == 0 && size > 0 ? static_cast<ULONG_PTR>(0xC0000011L) // STATUS_END_OF_FILE
                                                          : 0;
                ov->InternalHigh = static_cast<ULONG_PTR>(total);
                if (ov->hEvent != nullptr) {
                    SetEvent(ov->hEvent);
                }
                if (total == 0 && size > 0) {
                    SetLastError(ERROR_HANDLE_EOF);
                    return FALSE;
                }
                return TRUE;
            }
            LARGE_INTEGER next {};
            next.QuadPart = static_cast<LONGLONG>(pos + total);
            g_seek_ex.unsafe_call<BOOL>(h, next, nullptr, FILE_BEGIN);
            return TRUE;
        }

        auto WINAPI seek_ex(HANDLE h, LARGE_INTEGER distance, PLARGE_INTEGER out, DWORD method) -> BOOL {
            Tracked t {};
            if (method == FILE_END && lookup(h, t)) {
                distance.QuadPart += static_cast<LONGLONG>(virtual_size(t));
                method = FILE_BEGIN;
            }
            return g_seek_ex.unsafe_call<BOOL>(h, distance, out, method);
        }

        auto WINAPI seek(HANDLE h, LONG low, PLONG high, DWORD method) -> DWORD {
            Tracked t {};
            if (method == FILE_END && lookup(h, t)) {
                LARGE_INTEGER distance {};
                distance.QuadPart = high != nullptr ? (static_cast<LONGLONG>(*high) << 32) |
                                                          static_cast<DWORD>(low)
                                                    : low;
                distance.QuadPart += static_cast<LONGLONG>(virtual_size(t));
                LARGE_INTEGER result {};
                if (g_seek_ex.unsafe_call<BOOL>(h, distance, &result, FILE_BEGIN) == FALSE) {
                    return INVALID_SET_FILE_POINTER;
                }
                if (high != nullptr) {
                    *high = static_cast<LONG>(result.QuadPart >> 32);
                }
                SetLastError(NO_ERROR);
                return static_cast<DWORD>(result.QuadPart);
            }
            return g_seek.unsafe_call<DWORD>(h, low, high, method);
        }

        auto WINAPI size_ex(HANDLE h, PLARGE_INTEGER size) -> BOOL {
            Tracked t {};
            if (size != nullptr && lookup(h, t)) {
                size->QuadPart = static_cast<LONGLONG>(virtual_size(t));
                return TRUE;
            }
            return g_size_ex.unsafe_call<BOOL>(h, size);
        }

        auto WINAPI info(HANDLE h, LPBY_HANDLE_FILE_INFORMATION out) -> BOOL {
            const BOOL ok = g_info.unsafe_call<BOOL>(h, out);
            Tracked    t {};
            if (ok != FALSE && out != nullptr && lookup(h, t)) {
                const auto size     = virtual_size(t);
                out->nFileSizeHigh = static_cast<DWORD>(size >> 32);
                out->nFileSizeLow  = static_cast<DWORD>(size);
            }
            return ok;
        }

        auto WINAPI close(HANDLE h) -> BOOL {
            if (g_count.load(std::memory_order_acquire) != 0) {
                AcquireSRWLockExclusive(&g_lock);
                if (g_handles.erase(h) != 0) {
                    g_count.store(g_handles.size(), std::memory_order_release);
                }
                ReleaseSRWLockExclusive(&g_lock);
            }
            return g_close.unsafe_call<BOOL>(h);
        }

        auto WINAPI create_w(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                             DWORD disposition, DWORD flags, HANDLE templ) -> HANDLE {
            const int kind = t_bypass ? 0 : classify(name);
            if (kind != 0) {
                wait_for_build();
            }
            const auto h = g_create_w.unsafe_call<HANDLE>(name, access, share, sa, disposition, flags, templ);
            track(h, kind, flags);
            return h;
        }

        auto WINAPI create_a(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                             DWORD disposition, DWORD flags, HANDLE templ) -> HANDLE {
            int kind = 0;
            if (!t_bypass && name != nullptr) {
                wchar_t    wide[MAX_PATH * 2];
                const auto n = MultiByteToWideChar(CP_ACP, 0, name, -1, wide, static_cast<int>(std::size(wide)));
                kind         = n > 0 ? classify(wide) : 0;
            }
            if (kind != 0) {
                wait_for_build();
            }
            const auto h = g_create_a.unsafe_call<HANDLE>(name, access, share, sa, disposition, flags, templ);
            track(h, kind, flags);
            return h;
        }

        auto load_resource(HMODULE module, int id) -> std::string_view {
            const auto res = FindResourceW(module, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10)); // RT_RCDATA
            if (res == nullptr) {
                return {};
            }
            const auto data = LoadResource(module, res);
            const auto size = SizeofResource(module, res);
            return data != nullptr ? std::string_view(static_cast<const char *>(LockResource(data)), size)
                                   : std::string_view {};
        }

        auto WINAPI build_thread(LPVOID) -> DWORD {
            Bypass     bypass;
            auto      &st    = game_data_state();
            const auto start = std::chrono::steady_clock::now();
            try {
                g_patch = gamedata::build_virtual_patch(g_input);
                g_dat   = CreateFileW(g_dat_path.c_str(),
                                    GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr,
                                    OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL,
                                    nullptr);
                if (g_dat == INVALID_HANDLE_VALUE) {
                    throw gamedata::Error("Cannot open patch1.dat");
                }
                st.resources  = g_patch.resources;
                st.from_cache = g_patch.from_cache;
                st.build_ms   = static_cast<std::uint32_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count());
                g_ready.store(true, std::memory_order_release);
                st.status.store(GameDataState::ready, std::memory_order_release);
            } catch (const std::exception &e) {
                set_message(e.what());
                st.status.store(GameDataState::failed, std::memory_order_release);
            }
            SetEvent(g_built);
            return 0;
        }
    } // namespace

    auto game_data_state() -> GameDataState & {
        static constinit GameDataState state;
        return state;
    }

    void install_game_data(HMODULE module, const gamedata::Features &features) {
        auto &st      = game_data_state();
        st.configured = features.any();
        st.features   = features;
        if (!st.configured) {
            return;
        }
        try {
            wchar_t exe[MAX_PATH * 2];
            if (GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe))) == 0) {
                throw gamedata::Error("Cannot locate the game");
            }
            // watch_dogs.exe lives in bin\, the archives in data_win64\.
            const auto data_dir = std::filesystem::path(exe).parent_path().parent_path() / "data_win64";
            wchar_t    self[MAX_PATH * 2];
            GetModuleFileNameW(module, self, static_cast<DWORD>(std::size(self)));
            g_input.data_dir    = data_dir;
            g_input.cache       = std::filesystem::path(self).replace_extension(".cache");
            g_input.features    = features;
            g_input.towers_spec = load_resource(module, IDR_TOWER_FAST_TRAVEL_JSON);
            g_input.tuning_spec = load_resource(module, IDR_WORLD_TUNING_JSON);
            g_input.version     = plugin::version::string;
            if (g_input.towers_spec.empty() || g_input.tuning_spec.empty()) {
                throw gamedata::Error("Embedded data specs are missing");
            }
            g_fat_path = full_path((data_dir / "patch1.fat").c_str());
            g_dat_path = full_path((data_dir / "patch1.dat").c_str());
        } catch (const std::exception &e) {
            set_message(e.what());
            st.status.store(GameDataState::failed, std::memory_order_release);
            return;
        }

        g_built = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        // ReadFile and friends first: no patch1 handle is tracked before they are watched.
        bool ok = detail::arm(g_read, "ReadFile", reinterpret_cast<void *>(&read_file)) &&
                  detail::arm(g_seek_ex, "SetFilePointerEx", reinterpret_cast<void *>(&seek_ex)) &&
                  detail::arm(g_seek, "SetFilePointer", reinterpret_cast<void *>(&seek)) &&
                  detail::arm(g_size_ex, "GetFileSizeEx", reinterpret_cast<void *>(&size_ex)) &&
                  detail::arm(g_info, "GetFileInformationByHandle", reinterpret_cast<void *>(&info)) &&
                  detail::arm(g_close, "CloseHandle", reinterpret_cast<void *>(&close));
        ok = ok && detail::arm(g_create_w, "CreateFileW", reinterpret_cast<void *>(&create_w)) &&
             detail::arm(g_create_a, "CreateFileA", reinterpret_cast<void *>(&create_a));
        if (!ok || g_built == nullptr) {
            // Without every hook the virtual files would be inconsistent; the
            // CreateFile hooks are last, so without them nothing is ever tracked.
            set_message("could not hook the file APIs");
            st.status.store(GameDataState::failed, std::memory_order_release);
            g_create_w.reset();
            g_create_a.reset();
            if (g_built != nullptr) {
                SetEvent(g_built);
            }
            return;
        }
        st.armed = true;
        // Starts once the loader lock is released; the game waits for it only
        // when it first opens patch1.
        if (const auto thread = CreateThread(nullptr, 0, &build_thread, nullptr, 0, nullptr)) {
            CloseHandle(thread);
        } else {
            set_message("could not start the build thread");
            st.status.store(GameDataState::failed, std::memory_order_release);
            SetEvent(g_built);
        }
    }
} // namespace early
