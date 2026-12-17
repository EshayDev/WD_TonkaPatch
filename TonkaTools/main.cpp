// WD_TonkaTools: one archive builder for loose, FAT8 and generated packs.
// Patch1 outranks patch, so hide only the patch1 keys replaced in the merged index.
#include <Windows.h>
#include <safetyhook.hpp>
#include "pack_api.hpp"
#include "gameplay_bridge.hpp"
#include "gamedata/archive.hpp"
#include "packs.hpp"
#include "logger.hpp"
#include "registry/parsers.hpp"
#include <mini/ini.h>
#include <set>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;

constexpr std::uint32_t k_fat_magic   = 0x46415433;
constexpr std::uint32_t k_fat_version = 8;
constexpr std::uint64_t k_align       = 4096;

// ---- log ---------------------------------------------------------------------

fs::path g_data, g_ini;
bool g_game = false;
std::map<std::string,PackEntry> g_entries;
std::map<std::string,std::vector<fs::path>> g_asis;
std::map<std::string,std::pair<fs::path,std::string>> g_metadata;
std::string g_manifest;

void log_line(const std::string &text) {
    log::get("loader")->info("{}", text);
}

void stamp(const fs::path &path) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a))
        throw std::runtime_error("cannot stat " + path.string());
    g_manifest += std::format("{}:{}:{}:{}:{}\n", path.generic_string(), a.nFileSizeHigh,
        a.nFileSizeLow, a.ftLastWriteTime.dwHighDateTime, a.ftLastWriteTime.dwLowDateTime);
}

auto narrow(const std::wstring &w) -> std::string {
    if (w.empty()) {
        return {};
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

// ---- FAT8 --------------------------------------------------------------------

struct Entry {
    std::uint32_t b;      // usize << 3 | scheme, kept as stored
    std::uint32_t size;   // stored size
    std::uint64_t offset; // within its own .dat
};

struct Fat {
    std::uint32_t                   flags = 0;
    std::map<std::uint32_t, Entry>  entries;
    std::vector<std::uint8_t>       trailer;
};

auto u32(const std::vector<std::uint8_t> &d, std::size_t at) -> std::uint32_t {
    std::uint32_t v;
    std::memcpy(&v, d.data() + at, 4);
    return v;
}

void put32(std::vector<std::uint8_t> &d, std::uint32_t v) {
    const auto at = d.size();
    d.resize(at + 4);
    std::memcpy(d.data() + at, &v, 4);
}

auto disk_size(const fs::path &path) -> std::optional<std::uint64_t> {
    WIN32_FILE_ATTRIBUTE_DATA attrs {};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attrs) == FALSE) {
        return std::nullopt;
    }
    return (std::uint64_t {attrs.nFileSizeHigh} << 32) | attrs.nFileSizeLow;
}

// Called from the build thread (bypassing our own hooks).
auto read_whole(const fs::path &path, std::vector<std::uint8_t> &out) -> bool {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER size {};
    bool          ok = GetFileSizeEx(h, &size) != FALSE && size.QuadPart < (256LL << 20);
    if (ok) {
        out.resize(static_cast<std::size_t>(size.QuadPart));
        DWORD got = 0;
        ok        = ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) != FALSE &&
             got == out.size();
    }
    CloseHandle(h);
    return ok;
}

auto parse_fat(const fs::path &path, Fat &fat, std::string &error) -> bool {
    std::vector<std::uint8_t> d;
    if (!read_whole(path, d)) {
        error = "cannot read " + narrow(path.wstring());
        return false;
    }
    if (d.size() < 16 || u32(d, 0) != k_fat_magic || u32(d, 4) != k_fat_version) {
        error = "not a Watch_Dogs FAT8 archive: " + narrow(path.wstring());
        return false;
    }
    fat.flags         = u32(d, 8);
    const auto count  = u32(d, 12);
    const auto tables = 16 + std::size_t {count} * 16;
    if (tables > d.size()) {
        error = "truncated FAT: " + narrow(path.wstring());
        return false;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto at = 16 + std::size_t {i} * 16;
        const auto c  = u32(d, at + 8);
        Entry      e {u32(d, at + 4), c & 0x1FFFFFFF, (std::uint64_t {u32(d, at + 12)} << 3) | (c >> 29)};
        fat.entries.insert_or_assign(u32(d, at), e);
    }
    fat.trailer.assign(d.begin() + static_cast<std::ptrdiff_t>(tables), d.end());
    return true;
}

// ---- virtual patch -----------------------------------------------------------

struct Segment {
    std::uint64_t             start = 0; // virtual offset
    std::uint64_t             size  = 0;
    HANDLE                    file  = INVALID_HANDLE_VALUE; // private, overlapped; unset for memory
    std::vector<std::uint8_t> memory;                       // edited resources served from memory
    std::string               name;
};

// The game's archive key: 64-bit FNV-1 of the lower-case backslash path, folded to 32 bits.
auto path_hash(std::string_view path) -> std::uint32_t {
    std::uint64_t value = 0xCBF29CE484222325ULL;
    for (char c : path) {
        c     = c == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        value = (value * 0x100000001B3ULL) ^ static_cast<unsigned char>(c);
    }
    auto hash = static_cast<std::uint32_t>(value);
    return (hash >> 16) == 0xFFFF ? hash & ~0x10000U : hash;
}

enum class Kind : std::uint8_t { fat, dat };

struct Tracked {
    Kind kind;
};

safetyhook::InlineHook g_create_w;
safetyhook::InlineHook g_create_a;
safetyhook::InlineHook g_read;
safetyhook::InlineHook g_seek;
safetyhook::InlineHook g_seek_ex;
safetyhook::InlineHook g_size_ex;
safetyhook::InlineHook g_info;
safetyhook::InlineHook g_close;

std::wstring                        g_patch_fat_path;
std::wstring                        g_patch_dat_path;
std::wstring                        g_shaders_fat_path;
std::wstring                        g_shaders_dat_path;
std::wstring                        g_shaders_fat_target;
std::wstring                        g_shaders_dat_target;
fs::path                            g_folder;
std::vector<std::wstring>           g_pack_names;

bool                                g_sync_dlc = true;
std::vector<std::uint8_t>           g_fat; // virtual patch.fat
std::vector<Segment>                g_segments; // [0] is the real patch.dat
std::uint64_t                       g_dat_real = 0;
std::uint64_t                       g_dat_size = 0;
std::unordered_map<HANDLE, Tracked> g_handles;

// patch1 outranks patch, so a stock patch1 file would hide a mod's copy.
// Rename those keys on reads without changing any archive on disk.
struct KeyPatch {
    std::uint64_t at;  // file offset of the 4-byte key
    std::uint32_t key; // replacement key
};
std::wstring                                      g_patch1_fat_path;
std::unordered_set<std::uint32_t>                 g_hide;  // mod keys also in the stock patch1
std::unordered_set<std::uint32_t>                 g_known; // every key in patch and the stock patch1
std::unordered_map<HANDLE, std::vector<KeyPatch>> g_p1;
std::atomic<size_t>                               g_p1_count {0};

SRWLOCK             g_lock  = SRWLOCK_INIT;
HANDLE              g_built = nullptr;
enum class BuildState { building, ready, disabled };
std::atomic<BuildState> g_state {BuildState::building};
std::atomic<bool>   g_virtual {false}; // false: patch is left alone
std::atomic<size_t> g_count {0};
std::atomic<bool>   g_first_mod_read {false};
std::atomic<long>   g_served {0};
thread_local bool   t_bypass = false;

struct Bypass {
    bool saved = t_bypass;
    Bypass() { t_bypass = true; }
    Bypass(const Bypass &)                     = delete;
    auto operator=(const Bypass &) -> Bypass & = delete;
    ~Bypass() { t_bypass = saved; }
};

auto full_path(const wchar_t *name) -> std::wstring {
    wchar_t    buffer[MAX_PATH * 2];
    const auto n = GetFullPathNameW(name, static_cast<DWORD>(std::size(buffer)), buffer, nullptr);
    if (n == 0 || n >= std::size(buffer)) {
        return {};
    }
    return {buffer, n};
}

auto same_path(const std::wstring &a, const std::wstring &b) -> bool {
    return !a.empty() && !b.empty() &&
           CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), TRUE) ==
               CSTR_EQUAL;
}

auto ends_with(const wchar_t *name, std::size_t len, const wchar_t *suffix) -> bool {
    const auto n = std::wcslen(suffix);
    return len >= n && CompareStringOrdinal(name + len - n, static_cast<int>(n), suffix, static_cast<int>(n), TRUE) ==
                           CSTR_EQUAL;
}

enum Target : int { none = 0, patch_fat, patch_dat, shaders_fat, shaders_dat, patch1_fat };

auto classify(const wchar_t *name) -> int {
    if (name == nullptr) {
        return none;
    }
    const auto len = std::wcslen(name);
    if (ends_with(name, len, L".fat")) {
        // Archive opens show the game's load order; DLC archives included.
        log_line("open " + narrow(name));
    }
    const bool patch   = ends_with(name, len, L"\\patch.fat") || ends_with(name, len, L"\\patch.dat") ||
                       ends_with(name, len, L"/patch.fat") || ends_with(name, len, L"/patch.dat");
    const bool shaders = ends_with(name, len, L"shadersobj.fat") || ends_with(name, len, L"shadersobj.dat");
    const bool patch1  = ends_with(name, len, L"patch1.fat");
    if (!patch && !shaders && !patch1) {
        return none;
    }
    const auto full = full_path(name);
    if (same_path(full, g_patch1_fat_path)) {
        return patch1_fat;
    }
    if (same_path(full, g_patch_fat_path)) {
        return patch_fat;
    }
    if (same_path(full, g_patch_dat_path)) {
        return patch_dat;
    }
    if (same_path(full, g_shaders_fat_path)) {
        return shaders_fat;
    }
    if (same_path(full, g_shaders_dat_path)) {
        return shaders_dat;
    }
    return none;
}

auto wait_for_build() -> bool {
    if (g_state.load() == BuildState::building && WaitForSingleObject(g_built, 15000) != WAIT_OBJECT_0) {
        // Never switch archive views after a caller has already seen the stock index.
        auto expected = BuildState::building;
        if (g_state.compare_exchange_strong(expected, BuildState::disabled)) {
            SetEvent(g_built);
            log::get("loader")->error("Archive build timed out; using stock files for this session");
        }
    }
    return g_state.load() == BuildState::ready;
}

void track(HANDLE h, int target) {
    if (h == INVALID_HANDLE_VALUE || (target != patch_fat && target != patch_dat) ||
        !g_virtual.load(std::memory_order_acquire)) {
        return;
    }
    AcquireSRWLockExclusive(&g_lock);
    g_handles[h] = {target == patch_fat ? Kind::fat : Kind::dat};
    g_count.store(g_handles.size(), std::memory_order_release);
    ReleaseSRWLockExclusive(&g_lock);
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
    return t.kind == Kind::fat ? g_fat.size() : g_dat_size;
}

auto thread_event() -> HANDLE {
    thread_local HANDLE event = nullptr; // constant-initialized; created on first use
    if (event == nullptr) {
        event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    return event;
}

// Positional read on a private overlapped handle; safe from any thread.
auto read_at(HANDLE file, std::uint64_t offset, std::uint8_t *out, std::uint64_t size) -> bool {
    while (size > 0) {
        const auto chunk = static_cast<DWORD>(std::min<std::uint64_t>(size, 1U << 30));
        OVERLAPPED ov {};
        ov.Offset     = static_cast<DWORD>(offset);
        ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
        ov.hEvent     = thread_event();
        DWORD got     = 0;
        if (g_read.unsafe_call<BOOL>(file, out, chunk, &got, &ov) == FALSE && GetLastError() != ERROR_IO_PENDING) {
            return false;
        }
        if (GetOverlappedResult(file, &ov, &got, TRUE) == FALSE || got != chunk) {
            return false;
        }
        out += chunk;
        offset += chunk;
        size -= chunk;
    }
    return true;
}

auto fill(const Tracked &t, std::uint64_t pos, std::uint8_t *out, std::uint64_t size) -> bool {
    if (t.kind == Kind::fat) {
        std::memcpy(out, g_fat.data() + pos, size);
        return true;
    }
    const auto end = pos + size;
    for (const auto &seg : g_segments) {
        if (pos >= end) {
            break;
        }
        if (pos < seg.start) { // alignment padding before this segment
            const auto n = std::min(end, seg.start) - pos;
            std::memset(out, 0, n);
            out += n;
            pos += n;
            if (pos >= end) {
                break;
            }
        }
        const auto seg_end = seg.start + seg.size;
        if (pos >= seg_end) {
            continue;
        }
        const auto n = std::min(end, seg_end) - pos;
        if (!seg.memory.empty()) {
            std::memcpy(out, seg.memory.data() + (pos - seg.start), n);
        } else if (!read_at(seg.file, pos - seg.start, out, n)) {
            log_line(std::format("read failed: {} at {:#x} size {:#x} (error {})", seg.name, pos - seg.start, n,
                                 GetLastError()));
            return false;
        }
        if (&seg != &g_segments.front() && !g_first_mod_read.exchange(true)) {
            log_line("first read from a mod pack: " + seg.name);
        }
        out += n;
        pos += n;
    }
    if (pos < end) {
        std::memset(out, 0, end - pos);
    }
    return true;
}

auto p1_lookup(HANDLE h, std::vector<KeyPatch> &out) -> bool {
    if (t_bypass || g_p1_count.load(std::memory_order_acquire) == 0) {
        return false;
    }
    AcquireSRWLockShared(&g_lock);
    const auto it    = g_p1.find(h);
    const bool found = it != g_p1.end();
    if (found) {
        out = it->second;
    }
    ReleaseSRWLockShared(&g_lock);
    return found;
}

// Rename only keys covered by this read, including partial reads.
auto read_patch1(HANDLE h, LPVOID buffer, DWORD size, LPDWORD read, LPOVERLAPPED ov,
                 const std::vector<KeyPatch> &patches) -> BOOL {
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
    BOOL  ok  = g_read.unsafe_call<BOOL>(h, buffer, size, read, ov);
    DWORD got = 0;
    if (ok != FALSE) {
        got = ov != nullptr ? static_cast<DWORD>(ov->InternalHigh) : (read != nullptr ? *read : 0);
        if (ov == nullptr && read == nullptr) {
            LARGE_INTEGER zero {};
            LARGE_INTEGER after {};
            g_seek_ex.unsafe_call<BOOL>(h, zero, &after, FILE_CURRENT);
            got = static_cast<DWORD>(static_cast<std::uint64_t>(after.QuadPart) - pos);
        }
    } else if (ov != nullptr && GetLastError() == ERROR_IO_PENDING) {
        // Finish it here so the bytes can be edited before the game sees them.
        if (GetOverlappedResult(h, ov, &got, TRUE) == FALSE) {
            return FALSE;
        }
        if (read != nullptr) {
            *read = got;
        }
        ok = TRUE;
    } else {
        return FALSE;
    }
    auto *bytes = static_cast<std::uint8_t *>(buffer);
    for (const auto &p : patches) {
        for (std::uint64_t i = 0; i < 4; ++i) {
            const auto at = p.at + i;
            if (at >= pos && at < pos + got) {
                bytes[at - pos] = static_cast<std::uint8_t>(p.key >> (8 * i));
            }
        }
    }
    return ok;
}

// Plans the key renames for one open patch1.fat from its own contents.
auto plan_patch1(HANDLE h) -> std::vector<KeyPatch> {
    std::vector<KeyPatch> patches;
    LARGE_INTEGER         size {};
    if (g_size_ex.unsafe_call<BOOL>(h, &size) == FALSE || size.QuadPart < 16 || size.QuadPart > (64LL << 20)) {
        return patches;
    }
    std::vector<std::uint8_t> d(static_cast<std::size_t>(size.QuadPart));
    const bool                ok = read_at(h, 0, d.data(), d.size());
    LARGE_INTEGER             zero {};
    g_seek_ex.unsafe_call<BOOL>(h, zero, nullptr, FILE_BEGIN); // a synchronous handle's pointer moved
    if (!ok || u32(d, 0) != k_fat_magic) {
        log_line("patch1: cannot read the index; stock patch1 files stay on top");
        return patches;
    }
    const auto count = u32(d, 12);
    if (16 + std::size_t {count} * 16 > d.size()) {
        return patches;
    }
    std::unordered_set<std::uint32_t> keys;
    for (std::uint32_t i = 0; i < count; ++i) {
        keys.insert(u32(d, 16 + std::size_t {i} * 16));
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto key = u32(d, 16 + std::size_t {i} * 16);
        if (!g_hide.contains(key)) {
            continue;
        }
        // Keep the index sorted for the game's binary search, and avoid real keys.
        const auto prev = i > 0 ? u32(d, 16 + std::size_t {i - 1} * 16) : 0U;
        const auto next = i + 1 < count ? u32(d, 16 + std::size_t {i + 1} * 16) : 0xFFFFFFFFU;
        const auto free = [&](std::uint32_t k) { return !keys.contains(k) && !g_known.contains(k); };
        std::optional<std::uint32_t> pick;
        if (key + 1 < next && free(key + 1)) {
            pick = key + 1;
        } else if (key > prev + 1 && free(key - 1)) {
            pick = key - 1;
        }
        if (!pick) {
            log_line(std::format("patch1: no free key next to {:#010x}; its stock file stays on top", key));
            continue;
        }
        patches.push_back({16 + std::uint64_t {i} * 16, *pick});
    }
    return patches;
}

auto WINAPI read_file(HANDLE h, LPVOID buffer, DWORD size, LPDWORD read, LPOVERLAPPED ov) -> BOOL {
    Tracked t {};
    if (!lookup(h, t)) {
        std::vector<KeyPatch> patches;
        if (p1_lookup(h, patches)) {
            return read_patch1(h, buffer, size, read, ov, patches);
        }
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
    // Reads wholly inside the real patch.dat stay the game's own.
    if (t.kind == Kind::dat && pos + size <= g_dat_real) {
        return g_read.unsafe_call<BOOL>(h, buffer, size, read, ov);
    }
    const auto vsize = virtual_size(t);
    const auto total = pos >= vsize ? 0 : std::min<std::uint64_t>(size, vsize - pos);
    if (total > 0 && !fill(t, pos, static_cast<std::uint8_t *>(buffer), total)) {
        SetLastError(ERROR_READ_FAULT);
        return FALSE;
    }
    g_served.fetch_add(1, std::memory_order_relaxed);
    if (read != nullptr) {
        *read = static_cast<DWORD>(total);
    }
    if (ov != nullptr) {
        // Completed synchronously; GetOverlappedResult reads these fields.
        ov->Internal     = total == 0 && size > 0 ? static_cast<ULONG_PTR>(0xC0000011L) : 0; // STATUS_END_OF_FILE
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
        distance.QuadPart = high != nullptr ? (static_cast<LONGLONG>(*high) << 32) | static_cast<DWORD>(low) : low;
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
        const auto size    = virtual_size(t);
        out->nFileSizeHigh = static_cast<DWORD>(size >> 32);
        out->nFileSizeLow  = static_cast<DWORD>(size);
    }
    return ok;
}

auto WINAPI close(HANDLE h) -> BOOL {
    if (g_count.load(std::memory_order_acquire) != 0 || g_p1_count.load(std::memory_order_acquire) != 0) {
        AcquireSRWLockExclusive(&g_lock);
        if (g_handles.erase(h) != 0) {
            g_count.store(g_handles.size(), std::memory_order_release);
        }
        if (g_p1.erase(h) != 0) {
            g_p1_count.store(g_p1.size(), std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
    return g_close.unsafe_call<BOOL>(h);
}

auto open_target(LPCWSTR name, int target, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition,
                 DWORD flags, HANDLE templ) -> HANDLE {
    if (target != none && !wait_for_build()) {
        return g_create_w.unsafe_call<HANDLE>(name, access, share, sa, disposition, flags, templ);
    }
    const std::wstring *redirect = nullptr;
    if (target == shaders_fat && !g_shaders_fat_target.empty()) {
        redirect = &g_shaders_fat_target;
    } else if (target == shaders_dat && !g_shaders_dat_target.empty()) {
        redirect = &g_shaders_dat_target;
    }
    if (redirect != nullptr) {
        log_line("shaders: " + narrow(name) + " -> " + narrow(*redirect));
        return g_create_w.unsafe_call<HANDLE>(redirect->c_str(), access, share, sa, disposition, flags, templ);
    }
    const auto h = g_create_w.unsafe_call<HANDLE>(name, access, share, sa, disposition, flags, templ);
    if (target == patch1_fat) {
        if (h != INVALID_HANDLE_VALUE && !g_hide.empty()) {
            auto patches = plan_patch1(h);
            if (!patches.empty()) {
                static std::atomic<bool> logged {false};
                if (!logged.exchange(true)) {
                    log_line(std::format("patch1: hiding {} stock file(s) that mod packs replace", patches.size()));
                }
                AcquireSRWLockExclusive(&g_lock);
                g_p1[h] = std::move(patches);
                g_p1_count.store(g_p1.size(), std::memory_order_release);
                ReleaseSRWLockExclusive(&g_lock);
            }
        }
        return h;
    }
    track(h, target);
    return h;
}

auto WINAPI create_w(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition,
                     DWORD flags, HANDLE templ) -> HANDLE {
    const int target = t_bypass ? none : classify(name);
    if (target == none) {
        return g_create_w.unsafe_call<HANDLE>(name, access, share, sa, disposition, flags, templ);
    }
    return open_target(name, target, access, share, sa, disposition, flags, templ);
}

auto WINAPI create_a(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition,
                     DWORD flags, HANDLE templ) -> HANDLE {
    if (!t_bypass && name != nullptr) {
        wchar_t    wide[MAX_PATH * 2];
        const auto n = MultiByteToWideChar(CP_ACP, 0, name, -1, wide, static_cast<int>(std::size(wide)));
        if (n > 0) {
            const int target = classify(wide);
            if (target != none) {
                return open_target(wide, target, access, share, sa, disposition, flags, templ);
            }
        }
    }
    return g_create_a.unsafe_call<HANDLE>(name, access, share, sa, disposition, flags, templ);
}

auto open_private(const fs::path &path) -> HANDLE {
    return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
}

using Index = std::map<std::uint32_t, Entry>;
void conflict(const Index &, std::uint32_t, const std::string &);

// A folder of loose game files (paths relative to it, like an unpacked patch),
// served from memory as one segment.
auto load_folder(const fs::path &root, const std::string &name, std::map<std::uint32_t, Entry> &merged,
                 std::uint64_t &cursor) -> bool {
    Segment     seg;
    Index pending;
    std::size_t overrides = 0;
    std::size_t files     = 0;
    seg.start             = (cursor + k_align - 1) & ~(k_align - 1);
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        if (it->path().parent_path() == root) {
            const auto leaf = it->path().filename().wstring();
            const auto ext = it->path().extension().wstring();
            if (!_wcsicmp(leaf.c_str(),L"pack.ini") || !_wcsicmp(leaf.c_str(),L"edits.json") ||
                !_wcsicmp(ext.c_str(),L".dll") || !_wcsicmp(ext.c_str(),L".asi")) continue;
            if (g_asis.contains(name) && (!_wcsicmp(ext.c_str(),L".log") || !_wcsicmp(ext.c_str(),L".status") ||
                                          !_wcsicmp(ext.c_str(),L".tmp"))) continue;
        }
        std::vector<std::uint8_t> data;
        if (!read_whole(it->path(), data) || data.size() >= (1U << 29)) {
            log_line("pack " + name + ": cannot read " + narrow(it->path().wstring()) + "; skipped file");
            continue;
        }
        stamp(it->path());
        const auto relative = narrow(it->path().lexically_relative(root).wstring());
        seg.memory.resize((seg.memory.size() + 15) & ~std::size_t {15}, 0);
        const auto hash = path_hash(relative);
        overrides += merged.contains(hash) ? 1 : 0;
        conflict(merged,hash,name);
        pending.insert_or_assign(hash, Entry {0, static_cast<std::uint32_t>(data.size()), seg.start + seg.memory.size()});
        seg.memory.insert(seg.memory.end(), data.begin(), data.end());
        ++files;
    }
    if (!ec && !files && (g_entries.contains(name) || g_asis.contains(name))) return false;
    if (ec || files == 0) {
        log_line("pack " + name + ": folder empty or unreadable; skipped");
        return false;
    }
    seg.size = seg.memory.size();
    seg.name = name + " (folder)";
    if (seg.start + seg.size >= (1ULL << 35)) {
        log_line("pack " + name + ": exceeds archive size limit; skipped");
        return false;
    }
    for (const auto &[key,e] : pending) merged.insert_or_assign(key,e);
    log_line(std::format("pack {}: {} loose files ({} replace lower entries), {:.1f} MB at {:#x}", name, files,
                         overrides, static_cast<double>(seg.size) / 1048576.0, seg.start));
    cursor = seg.start + seg.size;
    g_segments.push_back(std::move(seg));
    return true;
}

auto owner_of(const Entry &e) -> const Segment & {
    for (const auto &s : g_segments) {
        if (e.offset >= s.start && e.offset + e.size <= s.start + s.size) return s;
    }
    throw std::runtime_error("invalid pack offset");
}

std::map<std::pair<std::string,std::string>,std::size_t> g_conflicts;
void conflict(const Index &index, std::uint32_t hash, const std::string &winner) {
    auto it = index.find(hash);
    if (it != index.end() && it->second.offset >= g_dat_real) {
        const auto &lower = owner_of(it->second).name;
        ++g_conflicts[{winner,lower}];
        log_line(std::format("overlap {:#010x}: {} wins over {}", hash, winner, lower));
    }
}

auto mod_resource(const Index &merged, const std::string &name) -> std::optional<gamedata::Bytes> {
        auto it = merged.find(path_hash(name));
        if (it == merged.end() || it->second.offset < g_dat_real) return std::nullopt;
        const auto &e = it->second;
        const auto &s = owner_of(e);
        auto off = e.offset - s.start;
        gamedata::Bytes bytes(e.size);
        if (!s.memory.empty()) std::memcpy(bytes.data(), s.memory.data()+off, e.size);
        else if (!read_at(s.file, off, bytes.data(), bytes.size())) throw gamedata::Error("Cannot read " + name);
        log_line("using " + name + " from " + s.name);
        if ((e.b & 7) == 3) return gamedata::decode_xmem(bytes, e.b >> 3);
        if (e.b & 7) throw gamedata::Error("Unknown compression for " + name);
        return bytes;
}

void sync_dlc(Index &merged, std::uint64_t &cursor) {
    const std::string prefix = "worlds/windy_city/generated/";
    const auto name = prefix+"entitylibrary_rt.fcb";
    const auto winner = mod_resource(merged,name);
    if (!winner) return;
    const auto stock = gamedata::Archive(g_data/"worlds/windy_city/windy_city.fat").read(name);
    if (!stock || *stock==*winner) return;
    // Bad Blood uses the base path in a separate campaign, not an overlay.
    for (const std::string id:{"dlc_exclusive","dlc_pill_people"}) {
        try {
            const auto path = g_data/"dlc"/id/(id+".fat");
            const auto target = prefix+"dlc/"+id+"/entitylibrary_rt.fcb";
            const auto key = path_hash(target);
            if (!fs::exists(path)) continue;
            if (merged.contains(key)) {
                log_line(id+": keeping explicit entity library");
                continue;
            }
            const auto dlc = gamedata::Archive(path).read(target);
            if (!dlc) continue;
            Segment seg;
            seg.name = id+" (synchronized)";
            std::size_t changed=0;
            seg.memory = gamedata::sync_entities(*stock,*winner,*dlc,changed);
            if (seg.memory.empty()) continue;
            seg.size = seg.memory.size();
            seg.start = (cursor+k_align-1)&~(k_align-1);
            if (seg.size >= (1U<<29) || seg.start+seg.size >= (1ULL<<35))
                throw gamedata::Error("DLC exceeds archive limits");
            const Entry entry{0,static_cast<std::uint32_t>(seg.size),seg.start};
            g_segments.push_back(std::move(seg));
            merged.emplace(key,entry);
            cursor = entry.offset+entry.size;
            log_line(std::format("{}: synchronized {} duplicate entities",id,changed));
        } catch (const std::exception &e) {
            log::get("loader")->error("{} synchronization skipped: {}",id,e.what());
        }
    }
}

struct Output {
    const Index &merged;
    std::optional<gamedata::Bytes> scratch;
    Segment segment;
    Index pending;
};
int provider_read(void *ctx,const char *name,const std::uint8_t **ptr,std::uint32_t *size) {
    try {
        auto &out = *static_cast<Output *>(ctx);
        out.scratch = mod_resource(out.merged,name);
        if (!out.scratch) return 0;
        *ptr = out.scratch->data();
        *size = static_cast<std::uint32_t>(out.scratch->size());
        return 1;
    } catch (...) { return -1; }
}
// All pack DLLs read the same immutable stock indices during this one build.
std::map<std::string,gamedata::Archive> g_stock;
int provider_stock(void *ctx,const char *name,const std::uint8_t **ptr,std::uint32_t *size) {
    try {
        auto &out = *static_cast<Output *>(ctx);
        for (const char *base : {"patch1.fat","patch.fat","common.fat","worlds/windy_city/windy_city.fat","videos.fat"}) {
            const auto &archive = g_stock.try_emplace(base,g_data/base).first->second;
            out.scratch = archive.read(name);
            if (!out.scratch) continue;
            *ptr = out.scratch->data();
            *size = static_cast<std::uint32_t>(out.scratch->size());
            return 1;
        }
        return 0;
    } catch (...) { return -1; }
}
bool provider_emit(void *ctx,std::uint32_t hash,const std::uint8_t *ptr,std::uint32_t size) {
    try {
        auto &out = *static_cast<Output *>(ctx);
        auto &bytes = out.segment.memory;
        if (!ptr || !size || size >= (1U<<29) || out.pending.contains(hash)) return false;
        bytes.resize((bytes.size()+15)&~std::size_t{15});
        out.pending.emplace(hash,Entry{0,size,out.segment.start+bytes.size()});
        bytes.insert(bytes.end(),ptr,ptr+size);
        return true;
    } catch (...) { return false; }
}
PackHostV1 host(const char *id, Output *out = nullptr) {
    const auto &[path,title] = g_metadata[id];
    return {g_ini.c_str(),g_data.c_str(),path.c_str(),id,g_manifest.c_str(),title.c_str(),g_game,out,
            out ? &provider_read : nullptr,out ? &provider_emit : nullptr,
            [](const char *s){ log_line(s); },nullptr,out ? &provider_stock : nullptr};
}
bool generate(PackEntry entry,const std::string &id,Index &merged,std::uint64_t &cursor) {
    Output out{merged,{}, {}, {}};
    auto &seg = out.segment;
    seg.start = (cursor+k_align-1)&~(k_align-1);
    seg.name = id;
    auto api = host(id.c_str(),&out);
    if (!entry(PackPhase::build,&api)) throw std::runtime_error("provider rejected pack");
    if (out.pending.empty()) return false;
    seg.size = seg.memory.size();
    if (seg.start + seg.size >= (1ULL<<35)) throw std::runtime_error("archive limit");
    for (const auto &[hash,e] : out.pending) {
        if (auto it=merged.find(hash); it!=merged.end() && it->second.offset >= g_dat_real)
            log_line(std::format("generated {:#010x}: {} over {}", hash,id,owner_of(it->second).name));
        merged.insert_or_assign(hash,e);
    }
    cursor = seg.start+seg.size;
    g_segments.push_back(std::move(seg));
    log_line(std::format("pack {}: {} generated resources",id,out.pending.size()));
    return true;
}

void build() {
    // Shaders: a plain redirect when the pack has both files.
    if (!g_shaders_fat_target.empty()) {
        if (!disk_size(g_shaders_fat_target) || !disk_size(g_shaders_dat_target)) {
            log_line("shaders: archive missing, keeping the stock shaders: " + narrow(g_shaders_fat_target));
            g_shaders_fat_target.clear();
            g_shaders_dat_target.clear();
        } else {
            log_line("shaders: using " + narrow(g_shaders_fat_target));
        }
    }

    Fat         base;
    std::string error;
    if (!parse_fat(g_patch_fat_path, base, error)) {
        log_line("patch: " + error + "; mod packs disabled");
        return;
    }
    const auto real = disk_size(g_patch_dat_path);
    if (!real) {
        log_line("patch: cannot size patch.dat; mod packs disabled");
        return;
    }
    g_dat_real = *real;

    Segment stock;
    stock.start = 0;
    stock.size  = g_dat_real;
    stock.file  = open_private(g_patch_dat_path);
    stock.name  = "patch.dat";
    if (stock.file == INVALID_HANDLE_VALUE) {
        log_line("patch: cannot open patch.dat; mod packs disabled");
        return;
    }
    g_segments.push_back(stock);

    // Lowest priority first, so later packs overwrite earlier ones.
    auto          merged = base.entries;
    std::uint64_t cursor = g_dat_real;
    std::size_t   loaded = 0;
    for (auto it = g_pack_names.rbegin(); it != g_pack_names.rend(); ++it) {
        const auto name = narrow(*it);
        if (auto entry = g_entries.find(name); entry != g_entries.end()) {
            try {
                if (generate(entry->second,name,merged,cursor)) ++loaded;
            } catch (const std::exception &e) {
                log::get("loader")->error("{} skipped: {}",name,e.what());
                g_entries.erase(entry);
                g_manifest += "skipped:" + name + "\n";
                continue;
            }
        }
        // A folder may carry its own FAT/DAT instead of loose files.
        const auto root = g_folder / *it;
        const auto base_path = fs::is_directory(root) ? root : g_folder;
        const auto fat_path = base_path / (*it + L".fat");
        const auto dat_path = base_path / (*it + L".dat");
        if (!disk_size(fat_path) && fs::is_directory(g_folder / *it)) {
            if (load_folder(g_folder / *it, name, merged, cursor)) {
                ++loaded;
            }
            continue;
        }
        Fat        pack;
        if (!parse_fat(fat_path, pack, error)) {
            log_line("pack " + name + ": " + error + "; skipped");
            continue;
        }
        const auto size = disk_size(dat_path);
        Segment    seg;
        seg.file = open_private(dat_path);
        if (!size || seg.file == INVALID_HANDLE_VALUE) {
            log_line("pack " + name + ": cannot open " + narrow(dat_path.wstring()) + "; skipped");
            continue;
        }
        stamp(fat_path);
        stamp(dat_path);
        seg.start = (cursor + k_align - 1) & ~(k_align - 1);
        seg.size  = *size;
        seg.name  = name + ".dat";
        if (seg.start + seg.size >= (std::uint64_t {1} << 35)) {
            CloseHandle(seg.file);
            log_line("pack " + name + ": virtual patch.dat would exceed 32 GB; skipped");
            continue;
        }
        std::size_t overrides = 0;
        std::size_t bad       = 0;
        for (const auto &[hash, e] : pack.entries) {
            if (e.offset + e.size > seg.size) {
                ++bad;
                continue;
            }
            Entry moved  = e;
            moved.offset = seg.start + e.offset;
            overrides += merged.contains(hash) ? 1 : 0;
            conflict(merged,hash,name);
            merged.insert_or_assign(hash, moved);
        }
        log_line(std::format("pack {}: {} resources ({} replace lower entries, {} out of range), {:.1f} MB at {:#x}",
                             name, pack.entries.size() - bad, overrides, bad,
                             static_cast<double>(seg.size) / 1048576.0, seg.start));
        cursor = seg.start + seg.size;
        g_segments.push_back(seg);
        ++loaded;
    }
    for (const auto &[pair,count] : g_conflicts)
        log_line(std::format("Conflict: {} wins over {} ({} shared {}).",pair.first,pair.second,count,count==1?"file":"files"));
    if (loaded == 0) {
        log_line("patch: no mod packs loaded; patch left alone");
        return;
    }
    if (g_sync_dlc) {
        try { sync_dlc(merged,cursor); }
        catch (const std::exception &e) { log::get("loader")->error("DLC synchronization skipped: {}",e.what()); }
    }

    g_dat_size = cursor;

    g_fat.clear();
    put32(g_fat, k_fat_magic);
    put32(g_fat, k_fat_version);
    put32(g_fat, base.flags);
    put32(g_fat, static_cast<std::uint32_t>(merged.size()));
    for (const auto &[hash, e] : merged) { // ascending hash, as the game expects
        put32(g_fat, hash);
        put32(g_fat, e.b);
        put32(g_fat, e.size | static_cast<std::uint32_t>((e.offset & 7) << 29));
        put32(g_fat, static_cast<std::uint32_t>(e.offset >> 3));
    }
    g_fat.insert(g_fat.end(), base.trailer.begin(), base.trailer.end());

    // Mod files that the stock patch1 also carries would lose to it.
    Fat stock_patch1;
    if (parse_fat(g_patch1_fat_path, stock_patch1, error)) {
        for (const auto &[hash, e] : merged) {
            g_known.insert(hash);
        }
        for (const auto &[hash, e] : stock_patch1.entries) {
            g_known.insert(hash);
            const auto it = merged.find(hash);
            if (it != merged.end() && it->second.offset >= g_dat_real) {
                g_hide.insert(hash);
                log_line(std::format("patch1: stock file {:#010x} replaced by a mod pack; hidden from patch1", hash));
            }
        }
    } else {
        log_line("patch1: " + error + "; stock patch1 files stay on top");
    }
    g_virtual.store(true, std::memory_order_release);
    log_line(std::format("patch: virtual archive ready, {} resources ({} stock), patch.dat {:.1f} MB virtual",
                         merged.size(), base.entries.size(), static_cast<double>(g_dat_size) / 1048576.0));
}

auto WINAPI build_thread(LPVOID) -> DWORD {
    Bypass     bypass;
    const auto start = GetTickCount64();
    try {
        build();
    } catch (const std::exception &e) {
        g_hide.clear();
        g_entries.clear();
        g_virtual.store(false);
        log::get("loader")->error("Archive build failed: {}", e.what());
    }
    g_stock.clear();
    log_line(std::format("build took {} ms", GetTickCount64() - start));
    auto expected = BuildState::building;
    if (!g_state.compare_exchange_strong(expected, BuildState::ready)) return 0;
    SetEvent(g_built);
    // Runtime components may open archives. Publish the complete index first.
    t_bypass = false;
    for (auto &[id,entry] : g_entries) {
        auto api = host(id.c_str());
        api.subscribe = &gameplay::subscribe;
        if (!entry(PackPhase::finish,&api)) log_line("Provider startup failed: " + id);
    }
    if (g_game) gameplay::connect();
    return 0;
}

auto resolve_api(const char *name) -> void * {
    for (const auto *module : {L"kernelbase.dll", L"kernel32.dll"}) {
        if (auto *h = GetModuleHandleW(module)) {
            if (auto *fn = GetProcAddress(h, name)) {
                return reinterpret_cast<void *>(fn);
            }
        }
    }
    return nullptr;
}

// Created disabled and enabled only once stored (see TonkaPatch's mem::arm_inline).
auto arm(safetyhook::InlineHook &slot, const char *name, void *detour) -> bool {
    auto *target = resolve_api(name);
    if (target == nullptr) {
        return false;
    }
    auto result = safetyhook::InlineHook::create(target, detour, safetyhook::InlineHook::StartDisabled);
    if (!result) {
        return false;
    }
    slot = std::move(*result);
    if (!slot.enable()) {
        slot.reset();
        return false;
    }
    return true;
}

auto ini_string(const fs::path &ini, const wchar_t *section, const wchar_t *key, const wchar_t *fallback) -> std::wstring {
    wchar_t buffer[2048];
    GetPrivateProfileStringW(section, key, fallback, buffer, static_cast<DWORD>(std::size(buffer)),
                             ini.c_str());
    std::wstring s = buffer;
    const auto   a = s.find_first_not_of(L" \t");
    const auto   b = s.find_last_not_of(L" \t");
    return a == std::wstring::npos ? std::wstring {} : s.substr(a, b - a + 1);
}

// Validate the entire dependency list before starting any module. Only explicit
// pack-local filenames are allowed; never scan for ASIs or search the game bin.
bool plan_asis(const packs::Pack &pack) {
    const auto root = packs::manifest(g_folder,pack.id).parent_path();
    if (root == g_folder || pack.asis.ends_with(',')) return false;
    std::istringstream names(pack.asis);
    std::set<std::string> seen;
    std::vector<fs::path> files;
    for (std::string name; std::getline(names,name,',');) {
        name = packs::trim(name);
        const auto key = packs::lower(name);
        if (!key.ends_with(".asi") || key.size() <= 4 || key.front() == '.' ||
            key.find_first_of("\\/:*?\"<>|") != key.npos || !seen.insert(key).second) return false;
        const auto file = root / fs::path(std::u8string(name.begin(),name.end()));
        std::error_code ec;
        if (!fs::is_regular_file(file,ec)) {
            log_line("Missing ASI: " + narrow(file.wstring()));
            return false;
        }
        files.push_back(file);
    }
    for (const auto &file : files) stamp(file);
    g_asis.emplace(pack.id,std::move(files));
    return true;
}

bool start_asis(const std::string &id) {
    const auto found = g_asis.find(id);
    if (!g_game || found == g_asis.end()) return true;
    for (const auto &file : found->second) {
        if (!LoadLibraryExW(file.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)) {
            const auto error = GetLastError();
            log_line(std::format("Cannot load {}: Windows error {}",narrow(file.wstring()),error));
            return false;
        }
        log_line("Loaded ASI: " + narrow(file.wstring()));
    }
    return true;
}

void select_packs(const mINI::INIStructure &ini, const std::wstring &shaders) {
    const auto settings = ini.get(ini.has("Loader") ? "Loader" : "TonkaTools");
    const auto enabled = hooks::default_parser<bool>{};
    g_sync_dlc = !settings.has("SyncDLCEntities") || enabled(settings.get("SyncDLCEntities"));
    std::vector<std::string> files;
    std::error_code ec;
    for (fs::directory_iterator it(g_folder,ec),end; !ec && it!=end; it.increment(ec)) {
        const auto &p = it->path();
        auto name = p.filename().wstring();
        if (name.starts_with(L".") || (GetFileAttributesW(p.c_str()) & FILE_ATTRIBUTE_HIDDEN)) continue;
        if (!it->is_directory(ec)) {
            if (_wcsicmp(p.extension().c_str(),L".fat") || !disk_size(fs::path(p).replace_extension(".dat"))) continue;
            name = p.stem().wstring();
        }
        if (!_wcsicmp(name.c_str(),L"shadersobj") || !_wcsicmp(name.c_str(),shaders.c_str())) continue;
        files.push_back(narrow(name));
    }
    if (ec) log_line("Pack discovery: " + ec.message());
    std::ranges::sort(files);
    files.erase(std::unique(files.begin(),files.end()),files.end());
    auto order = packs::arrange(g_ini,g_folder,files,ini,enabled(settings.get("AutoLoad")),log_line);
    if (fs::exists(g_ini)) stamp(g_ini);
    for (const auto &p : order) {
        if (!p.asis.empty() && !plan_asis(p)) {
            log_line("Invalid or incomplete ASI list; skipped " + p.id);
            continue;
        }
        const auto &lib = p.provider;
        if (!lib.empty()) {
            // Resolve exactly one explicitly named DLL in this pack, never scan for code.
            if (lib.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != lib.npos) {
                log_line("Invalid provider name for " + p.id);
                continue;
            }
            const auto meta = packs::manifest(g_folder,p.id);
            if (meta.parent_path() == g_folder) { log_line("Provider requires a folder: " + p.id); continue; }
            const auto dll = meta.parent_path()/(lib+".dll");
            const auto mod = LoadLibraryExW(dll.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
            const auto entry = mod ? reinterpret_cast<PackEntry>(GetProcAddress(mod,"TonkaPackV1")) : nullptr;
            if (!entry) {
                log_line("Provider unavailable: " + lib + " for " + p.id);
                if (mod) FreeLibrary(mod);
                continue;
            }
            stamp(dll);
            const auto spec = meta.parent_path()/"edits.json";
            if (fs::is_regular_file(spec)) stamp(spec);
            stamp(meta);
            g_metadata.emplace(p.id,std::pair{meta,p.title});
            g_entries[p.id] = entry;
        }
        g_pack_names.push_back(fs::path(std::u8string(p.id.begin(),p.id.end())).wstring());
        g_manifest += p.id + "\n";
        log_line("priority " + std::to_string(g_pack_names.size()) + ": " + p.id);
    }
}

void start(HMODULE module) {
    wchar_t self[MAX_PATH * 2];
    GetModuleFileNameW(module, self, static_cast<DWORD>(std::size(self)));
    const fs::path asi(self);
    wchar_t exe[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    // watch_dogs.exe lives in bin\, the archives in data_win64\.
    const auto game     = fs::path(exe).parent_path().parent_path();
    const auto data_dir = game / "data_win64";
    const auto ini      = fs::path(asi).replace_extension(".ini");

    g_data = data_dir;
    g_ini = ini;
    g_game = _wcsicmp(fs::path(exe).filename().c_str(), L"watch_dogs.exe") == 0;
    mINI::INIStructure config;
    mINI::INIFile(ini.string()).read(config);
    if (hooks::default_parser<bool>{}(config.get("Logging").get("Enabled")))
        log::init(fs::path(asi).replace_extension(".log").string());
    stamp(asi);
    log_line("WD_TonkaTools loaded");
    const auto section = config.has("Loader") ? L"Loader" : L"TonkaTools";
    g_folder = ini_string(ini, section, L"Folder", L"data_win64\\TonkaTools");
    if (g_folder.is_relative()) {
        g_folder = game / g_folder;
    }
    const auto shaders = ini_string(ini, section, L"Shaders", L"");
    select_packs(config, shaders);
    log_line("folder " + narrow(g_folder.wstring()) + ", packs " + std::to_string(g_pack_names.size()) +
             ", shaders \"" + narrow(shaders) + "\"");
    g_patch1_fat_path  = full_path((data_dir / "patch1.fat").c_str());
    g_patch_fat_path   = full_path((data_dir / "patch.fat").c_str());
    g_patch_dat_path   = full_path((data_dir / "patch.dat").c_str());
    g_shaders_fat_path = full_path((data_dir / "shadersobj.fat").c_str());
    g_shaders_dat_path = full_path((data_dir / "shadersobj.dat").c_str());
    if (!shaders.empty()) {
        g_shaders_fat_target = full_path((g_folder / (shaders + L".fat")).c_str());
        g_shaders_dat_target = full_path((g_folder / (shaders + L".dat")).c_str());
    }
    if (g_pack_names.empty() && shaders.empty()) {
        log_line("nothing configured");
        return;
    }

    g_built = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    // ReadFile and friends first: no handle is tracked before they are watched.
    bool ok = arm(g_read, "ReadFile", reinterpret_cast<void *>(&read_file)) &&
              arm(g_seek_ex, "SetFilePointerEx", reinterpret_cast<void *>(&seek_ex)) &&
              arm(g_seek, "SetFilePointer", reinterpret_cast<void *>(&seek)) &&
              arm(g_size_ex, "GetFileSizeEx", reinterpret_cast<void *>(&size_ex)) &&
              arm(g_info, "GetFileInformationByHandle", reinterpret_cast<void *>(&info)) &&
              arm(g_close, "CloseHandle", reinterpret_cast<void *>(&close));
    ok = ok && arm(g_create_w, "CreateFileW", reinterpret_cast<void *>(&create_w)) &&
         arm(g_create_a, "CreateFileA", reinterpret_cast<void *>(&create_a));
    if (!ok || g_built == nullptr) {
        log_line("could not hook the file APIs; disabled");
        g_create_w.reset();
        g_create_a.reset();
        return;
    }
    // A native pack may start its own workers. Finish installing every file
    // hook before giving any pack the opportunity to do that.
    log_line("File hooks ready");
    {
        Bypass bypass;
        std::erase_if(g_pack_names, [](const auto &name) {
            const auto id = narrow(name);
            if (!start_asis(id)) {
                g_entries.erase(id);
                g_manifest += "skipped:" + id + "\n";
                log_line("ASI startup failed; skipped " + id);
                return true;
            }
            auto it = g_entries.find(id);
            if (it == g_entries.end()) return false;
            auto api = host(id.c_str());
            if (it->second(PackPhase::prepare,&api)) return false;
            g_entries.erase(it);
            g_manifest += "skipped:" + id + "\n";
            log_line("Provider skipped " + id);
            return true;
        });
    }
    // Runs once the loader lock is released; the game waits for it only when
    // it first opens patch or shadersobj.
    if (const auto thread = CreateThread(nullptr, 0, &build_thread, nullptr, 0, nullptr)) {
        CloseHandle(thread);
    } else {
        log_line("could not start the build thread; disabled");
        g_state.store(BuildState::disabled);
        SetEvent(g_built);
    }
}
} // namespace

extern "C" BOOL WINAPI _DllMainCRTStartup(HINSTANCE, DWORD, LPVOID);

// Ultimate ASI Loader calls this after LoadLibrary returns, before RunGame.
extern "C" IMAGE_DOS_HEADER __ImageBase;
extern "C" __declspec(dllexport) void InitializeASI() {
    static std::once_flag once;
    std::call_once(once, [] {
        try { start(reinterpret_cast<HMODULE>(&__ImageBase)); }
        catch (const std::exception &e) { log::get("loader")->error("Startup failed: {}", e.what()); }
    });
}

extern "C" BOOL WINAPI asi_entry(HINSTANCE module, DWORD reason, LPVOID reserved) {
    // Process exit reclaims everything. Skip static teardown after other threads are gone.
    if (reason == DLL_PROCESS_DETACH && reserved) {
        return TRUE;
    }
    return _DllMainCRTStartup(module, reason, reserved);
}
