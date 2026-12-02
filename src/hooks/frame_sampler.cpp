// Sampling profiler for Frame Stats. About every millisecond a background
// thread looks at every thread in the process. A thread that used no CPU since
// the last tick (QueryThreadCycleTime unchanged) still sits where it was, so
// its previous sample is repeated without touching it. A thread that ran is
// suspended, its registers and the top of its stack are copied, and it is
// resumed; nothing is locked or allocated while a thread is suspended, so a
// sample can never wait on a lock the suspended thread holds. The stack copy
// is reduced to the return addresses into the game's code that pass a
// call-site check. When Frame Stats logs a spike or a summary, the samples in
// that span are reported per thread: how busy it was, where it was (game code,
// a wait in ntdll, the driver, ...) and the nearest game frames.
//
// The game presents from a pool of worker threads (a different one most
// frames), so those threads are tracked as "present" threads.
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <algorithm>
#include <array>
#include <atomic>
#include <format>
#include <intrin.h>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <tlhelp32.h>
#include <utility>
#include <vector>

#include <Windows.h>
#include <timeapi.h>

#include "logger.hpp" // IWYU pragma: keep

#include "hooks/frame_stats.hpp"
#include "hooks/hooks.hpp"

namespace hooks::frame_stats::sampler {
    namespace {
        constexpr std::size_t stack_words = 16 * 1024 / 8;
        constexpr std::size_t max_frames  = 6;
        constexpr std::size_t ring_size   = std::size_t {1} << 21; // 96 MB
        constexpr std::size_t sig_frames  = 3;
        // Threads listed per spike besides the present threads.
        constexpr std::size_t busy_threads_per_spike = 5;

        auto qpc() -> std::int64_t {
            LARGE_INTEGER v {};
            QueryPerformanceCounter(&v);
            return v.QuadPart;
        }

        auto to_ms(std::int64_t ticks) -> double {
            static const double freq = [] {
                LARGE_INTEGER v {};
                QueryPerformanceFrequency(&v);
                return static_cast<double>(v.QuadPart);
            }();
            return static_cast<double>(ticks) * 1000.0 / freq;
        }

        using Frames = std::array<std::uint32_t, max_frames>; // game RVAs

        struct Sample {
            std::int64_t  t {0};
            std::uint64_t rip {0};
            std::uint32_t slot {0};
            std::uint16_t n {0};
            std::uint8_t  ran {0};
            std::uint8_t  pad {0};
            Frames        frames {};
        };

        struct Thread {
            DWORD          tid {0};
            HANDLE         handle {nullptr};
            std::uintptr_t stack_base {0};
            std::string    label;
            std::string    root; // outermost game frames, found later
            bool           alive {true};
            bool           present {false};
            bool           main {false};
            ULONG64        cycles {0};
            bool           has_last {false};
            std::uint64_t  last_rip {0};
            std::uint16_t  last_n {0};
            Frames         last_frames {};
        };

        struct Window {
            std::int64_t t0 {0};
            std::int64_t t1 {0};
            double       ms {0.0};
            bool         spike {false};
        };

        std::atomic<DWORD>  g_present_tid {0};
        std::atomic<bool>   g_started {false};
        std::mutex          g_queue_mutex;
        std::vector<Window> g_queue;
        int                 g_top_n = 4;

        // The game module and the span of its executable sections.
        std::uintptr_t g_game_base = 0;
        std::uintptr_t g_game_end  = 0;
        std::uintptr_t g_code_lo   = 0;
        std::uintptr_t g_code_hi   = 0;

        // Everything below is only touched by the sampler thread.
        std::vector<Thread> g_threads; // indices are stable; dead threads stay
        std::vector<Sample> g_ring;
        std::size_t         g_next   = 0;
        std::size_t         g_filled = 0;
        alignas(16) CONTEXT g_ctx;
        std::array<std::uint64_t, stack_words> g_stack {};
        // Cost of the sampler itself since the last summary.
        std::int64_t  g_tick_ticks = 0;
        std::uint64_t g_ticks      = 0;
        std::uint64_t g_suspends   = 0;
        // Thread cycle counts are in TSC units. Suspending a thread makes it
        // run a little kernel code, so a thread only counts as having run
        // when it used more than this many cycles since the last tick.
        ULONG64 g_ran_threshold = 100000;

        // ---- Modules and names ------------------------------------------------

        struct Module {
            std::uintptr_t                                      base {0};
            std::uintptr_t                                      end {0};
            std::string                                         name;
            std::vector<std::pair<std::uint32_t, const char *>> exports; // sorted by rva
        };
        std::vector<Module> g_modules;

        void load_exports(Module &m) {
            __try {
                const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(m.base);
                const auto *nt =
                    reinterpret_cast<const IMAGE_NT_HEADERS64 *>(m.base + dos->e_lfanew);
                const auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
                if (dir.VirtualAddress == 0) {
                    return;
                }
                const auto *exp =
                    reinterpret_cast<const IMAGE_EXPORT_DIRECTORY *>(m.base + dir.VirtualAddress);
                const auto *names = reinterpret_cast<const DWORD *>(m.base + exp->AddressOfNames);
                const auto *ords =
                    reinterpret_cast<const WORD *>(m.base + exp->AddressOfNameOrdinals);
                const auto *funcs =
                    reinterpret_cast<const DWORD *>(m.base + exp->AddressOfFunctions);
                for (DWORD i = 0; i < exp->NumberOfNames; ++i) {
                    const DWORD rva = funcs[ords[i]]; // NOLINT
                    if (rva >= dir.VirtualAddress && rva < dir.VirtualAddress + dir.Size) {
                        continue; // forwarder
                    }
                    m.exports.emplace_back(
                        rva,
                        reinterpret_cast<const char *>(m.base + names[i])); // NOLINT
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }

        auto module_of(std::uintptr_t a) -> const Module * {
            for (const auto &m : g_modules) {
                if (a >= m.base && a < m.end) {
                    return &m;
                }
            }
            MEMORY_BASIC_INFORMATION mbi {};
            if (VirtualQuery(reinterpret_cast<const void *>(a), &mbi, sizeof(mbi)) == 0 ||
                mbi.Type != MEM_IMAGE || mbi.AllocationBase == nullptr) {
                return nullptr;
            }
            Module m;
            m.base          = reinterpret_cast<std::uintptr_t>(mbi.AllocationBase);
            const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(m.base);
            const auto *nt  = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(m.base + dos->e_lfanew);
            m.end           = m.base + nt->OptionalHeader.SizeOfImage;
            std::array<char, MAX_PATH> path {};
            GetModuleFileNameA(static_cast<HMODULE>(mbi.AllocationBase), path.data(), MAX_PATH);
            const std::string_view full(path.data());
            m.name            = std::string(full.substr(full.find_last_of("\\/") + 1));
            std::string lower = m.name;
            std::ranges::transform(lower, lower.begin(), [](char c) {
                return static_cast<char>(std::tolower(c));
            });
            bool system = false;
            for (const char *sys : {"ntdll.dll",
                                    "kernelbase.dll",
                                    "kernel32.dll",
                                    "win32u.dll",
                                    "user32.dll",
                                    "gdi32.dll",
                                    "combase.dll",
                                    "dxgi.dll",
                                    "d3d11.dll",
                                    "ucrtbase.dll",
                                    "msvcr100.dll",
                                    "msvcr110.dll"}) {
                system = system || lower == sys;
            }
            if (system) {
                load_exports(m);
                std::ranges::sort(m.exports);
            }
            g_modules.push_back(std::move(m));
            return &g_modules.back();
        }

        auto game_rva(std::uint64_t a) -> std::string {
            return std::format("Disrupt+0x{:X}", a - g_game_base);
        }

        // "game code", a system module's nearest export
        // ("ntdll.dll!NtWaitForSingleObject"), or a module name.
        auto where(std::uint64_t rip) -> std::string {
            if (rip >= g_game_base && rip < g_game_end) {
                return "game code";
            }
            const Module *m = module_of(rip);
            if (m == nullptr) {
                return rip == 0 ? "no context" : "unknown";
            }
            if (!m->exports.empty()) {
                const auto rva = static_cast<std::uint32_t>(rip - m->base);
                auto it = std::ranges::upper_bound(m->exports,
                                                   rva,
                                                   {},
                                                   &std::pair<std::uint32_t, const char *>::first);
                if (it != m->exports.begin()) {
                    return std::format("{}!{}", m->name, std::prev(it)->second);
                }
            }
            return m->name;
        }

        // Like where(), but a module without exports (a driver) gets its exact
        // offset, so a spin loop shows up as a handful of addresses.
        auto where_exact(std::uint64_t rip) -> std::string {
            if (rip < g_game_base || rip >= g_game_end) {
                const Module *m = module_of(rip);
                if (m != nullptr && m->exports.empty()) {
                    return std::format("{}+0x{:X}", m->name, rip - m->base);
                }
            }
            return where(rip);
        }

        // ---- Thread list ------------------------------------------------------

        struct ThreadBasicInfo {
            LONG      exit_status;
            PVOID     teb;
            HANDLE    pid;
            HANDLE    tid;
            ULONG_PTR affinity;
            LONG      priority;
            LONG      base_priority;
        };
        using NtQueryInformationThreadFn = LONG(NTAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
        using GetThreadDescriptionFn     = HRESULT(WINAPI *)(HANDLE, PWSTR *);

        auto read_stack_base(std::uintptr_t teb) -> std::uintptr_t {
            __try {
                return *reinterpret_cast<const std::uintptr_t *>(teb + 8); // NT_TIB.StackBase
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        auto thread_label(HANDLE h, std::uintptr_t start) -> std::string {
            static const auto describe = reinterpret_cast<GetThreadDescriptionFn>(
                GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription"));
            std::string name;
            PWSTR       wide = nullptr;
            if (describe != nullptr && SUCCEEDED(describe(h, &wide)) && wide != nullptr) {
                std::array<char, 128> buf {};
                WideCharToMultiByte(CP_UTF8,
                                    0,
                                    wide,
                                    -1,
                                    buf.data(),
                                    static_cast<int>(buf.size()),
                                    nullptr,
                                    nullptr);
                name = buf.data();
                LocalFree(wide);
            }
            std::string entry;
            if (start >= g_game_base && start < g_game_end) {
                entry = game_rva(start);
            } else if (start != 0) {
                const Module *m = module_of(start);
                entry           = m != nullptr ? std::format("{}+0x{:X}", m->name, start - m->base)
                                               : std::string("?");
            }
            return name.empty() ? std::format("start {}", entry)
                                : std::format("\"{}\", start {}", name, entry);
        }

        auto is_call_site(std::uint64_t ra) -> bool;

        // The game frames nearest the bottom of a thread's stack say what the
        // thread is (its loop), unlike the CRT start address most share. The
        // bottom of a stack is stable, so it is read without suspending.
        // Reads only the committed, unguarded pages just below the stack
        // base; a stack's guard page must never be touched, or the thread can
        // no longer grow its stack. Returns the words read into g_stack, the
        // last one being nearest the base.
        auto read_bottom(std::uintptr_t base, std::size_t words) -> std::size_t {
            MEMORY_BASIC_INFORMATION mbi {};
            if (VirtualQuery(reinterpret_cast<const void *>(base - 8), &mbi, sizeof(mbi)) == 0 ||
                mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
                return 0;
            }
            const auto           lowest = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
            const std::uintptr_t start  = std::max(lowest, base - words * 8);
            const std::size_t    n      = (base - start) / 8;
            __try {
                std::memcpy(g_stack.data(), reinterpret_cast<const void *>(start), n * 8);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
            return n;
        }

        void find_root(Thread &t) {
            if (!t.root.empty() || t.stack_base == 0) {
                return;
            }
            const std::size_t words = read_bottom(t.stack_base, 1024);
            std::string       root;
            int               found = 0;
            for (std::size_t i = words; i-- > 0 && found < 3;) {
                if (is_call_site(g_stack[i])) {
                    root +=
                        std::format("{}+0x{:X}", found == 0 ? "" : " > ", g_stack[i] - g_game_base);
                    ++found;
                }
            }
            if (found > 0) {
                t.root = "root " + root;
            }
        }

        void refresh_threads(DWORD main_tid) {
            static const auto query = reinterpret_cast<NtQueryInformationThreadFn>(
                GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap == INVALID_HANDLE_VALUE || query == nullptr) {
                return;
            }
            const DWORD        pid  = GetCurrentProcessId();
            const DWORD        self = GetCurrentThreadId();
            std::vector<DWORD> seen;
            THREADENTRY32      te {};
            te.dwSize = sizeof(te);
            for (BOOL ok = Thread32First(snap, &te); ok != FALSE; ok = Thread32Next(snap, &te)) {
                if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) {
                    continue;
                }
                seen.push_back(te.th32ThreadID);
                if (std::ranges::any_of(g_threads, [&](const Thread &t) {
                        return t.alive && t.tid == te.th32ThreadID;
                    })) {
                    continue;
                }
                HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                          THREAD_QUERY_INFORMATION,
                                      FALSE,
                                      te.th32ThreadID);
                if (h == nullptr) {
                    continue;
                }
                ThreadBasicInfo info {};
                std::uintptr_t  start {0};
                if (query(h, 0, &info, sizeof(info), nullptr) < 0 || info.teb == nullptr) {
                    CloseHandle(h);
                    continue;
                }
                query(h, 9, &start, sizeof(start), nullptr); // ThreadQuerySetWin32StartAddress
                Thread t;
                t.tid        = te.th32ThreadID;
                t.handle     = h;
                t.stack_base = read_stack_base(reinterpret_cast<std::uintptr_t>(info.teb));
                t.main       = t.tid == main_tid;
                t.label      = thread_label(h, start);
                QueryThreadCycleTime(h, &t.cycles);
                g_threads.push_back(std::move(t));
            }
            CloseHandle(snap);
            for (auto &t : g_threads) {
                if (t.alive) {
                    find_root(t);
                }
                if (t.alive && std::ranges::find(seen, t.tid) == seen.end()) {
                    t.alive = false;
                    CloseHandle(t.handle);
                    t.handle = nullptr;
                }
            }
        }

        // The process's first thread, which runs WinMain.
        auto find_main_thread() -> DWORD {
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap == INVALID_HANDLE_VALUE) {
                return 0;
            }
            const DWORD   pid       = GetCurrentProcessId();
            DWORD         best      = 0;
            std::uint64_t best_time = ~std::uint64_t {0};
            THREADENTRY32 te {};
            te.dwSize = sizeof(te);
            for (BOOL ok = Thread32First(snap, &te); ok != FALSE; ok = Thread32Next(snap, &te)) {
                if (te.th32OwnerProcessID != pid) {
                    continue;
                }
                HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
                if (h == nullptr) {
                    continue;
                }
                FILETIME created {}, exited {}, kernel {}, user {};
                if (GetThreadTimes(h, &created, &exited, &kernel, &user) != FALSE) {
                    const std::uint64_t t =
                        (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) |
                        created.dwLowDateTime;
                    if (t < best_time) {
                        best_time = t;
                        best      = te.th32ThreadID;
                    }
                }
                CloseHandle(h);
            }
            CloseHandle(snap);
            return best;
        }

        auto find_game_module() -> bool {
            HMODULE mod = GetModuleHandleW(L"Disrupt_b64.dll");
            if (mod == nullptr) {
                return false;
            }
            const auto  base = reinterpret_cast<std::uintptr_t>(mod);
            const auto *dos  = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
            const auto *nt   = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
            g_game_base      = base;
            g_game_end       = base + nt->OptionalHeader.SizeOfImage;
            const auto *sec  = IMAGE_FIRST_SECTION(nt);
            for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) { // NOLINT
                if ((sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) {
                    continue;
                }
                const std::uintptr_t lo = base + sec->VirtualAddress;
                const std::uintptr_t hi = lo + std::max(sec->Misc.VirtualSize, sec->SizeOfRawData);
                g_code_lo               = g_code_lo == 0 ? lo : std::min(g_code_lo, lo);
                g_code_hi               = std::max(g_code_hi, hi);
            }
            return g_code_lo != 0;
        }

        // ---- Sampling ---------------------------------------------------------

        auto in_code(std::uint64_t a) -> bool {
            return a >= g_code_lo + 8 && a < g_code_hi;
        }

        // True when the bytes before `ra` end in a call: E8 rel32, or FF /2
        // with any addressing form whose length lands exactly on `ra`.
        auto is_call_site(std::uint64_t ra) -> bool {
            if (!in_code(ra)) {
                return false;
            }
            const auto *p = reinterpret_cast<const std::uint8_t *>(ra);
            if (p[-5] == 0xE8) { // NOLINT
                return true;
            }
            for (int k = 2; k <= 7; ++k) {
                const std::uint8_t *op = p - k; // NOLINT
                if (op[0] != 0xFF) {
                    continue;
                }
                const std::uint8_t modrm = op[1];
                if (((modrm >> 3) & 7) != 2) {
                    continue;
                }
                const int mod = modrm >> 6;
                const int rm  = modrm & 7;
                int       len = 2;
                if (mod != 3 && rm == 4) {
                    ++len; // SIB
                    if (mod == 0 && (op[2] & 7) == 5) {
                        len += 4;
                    }
                }
                if (mod == 0 && rm == 5) {
                    len += 4; // rip-relative
                } else if (mod == 1) {
                    len += 1;
                } else if (mod == 2) {
                    len += 4;
                }
                if (len == k) {
                    return true;
                }
            }
            return false;
        }

        auto copy_stack(std::uintptr_t rsp, std::uintptr_t base) -> std::size_t {
            if (rsp == 0 || rsp >= base || (rsp & 7) != 0) {
                return 0;
            }
            std::size_t words = std::min<std::size_t>((base - rsp) / 8, stack_words);
            // Stay inside RSP's committed, unguarded region (a syscall, no
            // user-mode locks, so it is safe while the thread is suspended).
            MEMORY_BASIC_INFORMATION mbi {};
            if (VirtualQuery(reinterpret_cast<const void *>(rsp), &mbi, sizeof(mbi)) == 0 ||
                mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
                return 0;
            }
            const std::uintptr_t region_end =
                reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
            words = std::min<std::size_t>(words, (region_end - rsp) / 8);
            __try {
                std::memcpy(g_stack.data(), reinterpret_cast<const void *>(rsp), words * 8);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
            return words;
        }

        // Fills the thread's last sample from a fresh suspend.
        auto capture(Thread &t) -> bool {
            // Between SuspendThread and ResumeThread: no locks, no allocation.
            if (SuspendThread(t.handle) == static_cast<DWORD>(-1)) {
                return false;
            }
            g_ctx.ContextFlags      = CONTEXT_CONTROL;
            const bool        ok    = GetThreadContext(t.handle, &g_ctx) != FALSE;
            const std::size_t words = ok ? copy_stack(g_ctx.Rsp, t.stack_base) : 0;
            ResumeThread(t.handle);
            ++g_suspends;
            if (!ok) {
                return false;
            }
            t.last_rip = g_ctx.Rip;
            t.last_n   = 0;
            for (std::size_t i = 0; i < words && t.last_n < max_frames; ++i) {
                if (is_call_site(g_stack[i])) {
                    t.last_frames[t.last_n++] =
                        static_cast<std::uint32_t>(g_stack[i] - g_game_base);
                }
            }
            t.has_last = true;
            return true;
        }

        void tick() {
            const std::int64_t now     = qpc();
            const DWORD        present = g_present_tid.load(std::memory_order_relaxed);
            for (std::size_t i = 0; i < g_threads.size(); ++i) {
                Thread &t = g_threads[i];
                if (!t.alive) {
                    continue;
                }
                if (t.tid == present) {
                    t.present = true;
                }
                ULONG64 cycles {0};
                if (QueryThreadCycleTime(t.handle, &cycles) == FALSE) {
                    continue;
                }
                const bool ran = cycles - t.cycles > g_ran_threshold;
                t.cycles       = cycles;
                // A thread that has not run is exactly where it was.
                if ((ran || !t.has_last) && !capture(t)) {
                    continue;
                }
                Sample &s = g_ring[g_next];
                s.t       = now;
                s.rip     = t.last_rip;
                s.slot    = static_cast<std::uint32_t>(i);
                s.n       = t.last_n;
                s.ran     = ran ? 1 : 0;
                s.frames  = t.last_frames;
                g_next    = (g_next + 1) % ring_size;
                g_filled  = std::min(g_filled + 1, ring_size);
            }
            g_tick_ticks += qpc() - now;
            ++g_ticks;
        }

        // ---- Reports ----------------------------------------------------------

        using Sig = std::array<std::uint32_t, sig_frames>;

        auto sig_of(const Sample &s) -> Sig {
            Sig         sig {};
            std::size_t i = 0;
            if (s.rip >= g_code_lo && s.rip < g_code_hi) {
                sig[i++] = static_cast<std::uint32_t>(s.rip - g_game_base);
            }
            for (std::uint16_t f = 0; f < s.n && i < sig_frames; ++f) {
                sig[i++] = s.frames[f];
            }
            return sig;
        }

        auto chain_text(const Sig &sig) -> std::string {
            std::string chain;
            for (std::uint32_t a : sig) {
                if (a != 0) {
                    chain += std::format("{}Disrupt+0x{:X}", chain.empty() ? "" : " < ", a);
                }
            }
            return chain.empty() ? "(no game frames)" : chain;
        }

        struct Agg {
            int                                          n {0};
            int                                          ran {0};
            std::map<std::uint64_t, int>                 rips; // named after collecting
            std::map<Sig, int>                           sigs;
            std::map<std::pair<std::uint64_t, Sig>, int> place_sigs; // spikes only
        };

        template<typename F>
        void for_window(const Window &w, F &&f) {
            for (std::size_t k = 0; k < g_filled; ++k) {
                const Sample &s = g_ring[(g_next + ring_size - 1 - k) % ring_size];
                if (s.t > w.t1) {
                    continue;
                }
                if (s.t < w.t0) {
                    break;
                }
                f(s);
            }
        }

        template<typename M>
        auto top(const M &m, std::size_t count) {
            std::vector<std::pair<int, typename M::key_type>> v;
            for (const auto &[k, c] : m) {
                v.emplace_back(c, k);
            }
            std::ranges::sort(v, [](const auto &a, const auto &b) { return a.first > b.first; });
            if (v.size() > count) {
                v.resize(count);
            }
            return v;
        }

        auto thread_name(const Thread &t) -> std::string {
            return std::format("tid {}{}{} ({}{}{})",
                               t.tid,
                               t.present ? " present" : "",
                               t.main ? " main" : "",
                               t.root,
                               t.root.empty() ? "" : ", ",
                               t.label);
        }

        void report_thread(const Thread &t, const Agg &a, std::size_t chains) {
            const auto pct = [&a](int c) {
                return 100.0 * c / a.n;
            };
            std::map<std::string, int> places;
            for (const auto &[rip, c] : a.rips) {
                places[where(rip)] += c;
            }
            std::string at;
            for (const auto &[c, name] : top(places, 4)) {
                at += std::format("{}{} {:.0f}%", at.empty() ? "" : ", ", name, pct(c));
            }
            log::get()->info("Sampler:  {}: busy {:.0f}% of {}; at {}",
                             thread_name(t),
                             pct(a.ran),
                             a.n,
                             at);
            // Each chain with where its samples stopped, so a wait shows the
            // game code that waits.
            std::map<std::string, int> chains_at;
            for (const auto &[key, c] : a.place_sigs) {
                chains_at[std::format("[{}] {}", where(key.first), chain_text(key.second))] += c;
            }
            for (const auto &[c, text] : top(chains_at, chains)) {
                log::get()->info("Sampler:    {:5.1f}% {}", pct(c), text);
            }
        }

        void report_spike(const Window &w) {
            std::map<std::uint32_t, Agg> per;
            for_window(w, [&](const Sample &s) {
                Agg &a = per[s.slot];
                ++a.n;
                a.ran += s.ran;
                ++a.rips[s.rip];
                ++a.place_sigs[{s.rip, sig_of(s)}];
            });
            // Present threads and the main thread first, then the busiest others.
            std::vector<std::pair<int, std::uint32_t>> busy;
            for (const auto &[slot, a] : per) {
                if (!g_threads[slot].present && !g_threads[slot].main && a.ran * 4 >= a.n) {
                    busy.emplace_back(a.ran, slot);
                }
            }
            std::ranges::sort(busy, std::greater {});
            log::get()->info("Sampler: spike {:.1f} ms, {} threads sampled, {} busy (>= 25%):",
                             w.ms,
                             per.size(),
                             busy.size());
            for (const auto &[slot, a] : per) {
                if (g_threads[slot].present || g_threads[slot].main) {
                    report_thread(g_threads[slot], a, static_cast<std::size_t>(g_top_n));
                }
            }
            for (std::size_t i = 0; i < busy.size() && i < busy_threads_per_spike; ++i) {
                report_thread(g_threads[busy[i].second],
                              per[busy[i].second],
                              static_cast<std::size_t>(g_top_n));
            }
        }

        // Summary: how busy each thread was, with the hottest chains of the
        // busiest few. Places are left out to keep it quick.
        void report_summary(const Window &w) {
            std::map<std::uint32_t, Agg> per;
            std::int64_t                 oldest = w.t1;
            for_window(w, [&](const Sample &s) {
                Agg &a = per[s.slot];
                ++a.n;
                a.ran += s.ran;
                if (s.ran != 0) {
                    ++a.sigs[sig_of(s)];
                    ++a.rips[s.rip];
                }
                oldest = std::min(oldest, s.t);
            });
            std::vector<std::pair<int, std::uint32_t>> busy;
            for (const auto &[slot, a] : per) {
                if (a.ran * 50 >= a.n) {
                    busy.emplace_back(a.ran, slot);
                }
            }
            std::ranges::sort(busy, std::greater {});
            const double us_per_tick =
                g_ticks == 0 ? 0.0 : to_ms(g_tick_ticks) * 1000.0 / static_cast<double>(g_ticks);
            log::get()->info(
                "Sampler: last {:.0f} s ({:.0f} s sampled): {} threads, {} busy >= 2%; sampler {:.0f} "
                "us per tick, {:.1f} suspends per tick",
                w.ms / 1000.0,
                to_ms(w.t1 - oldest) / 1000.0,
                per.size(),
                busy.size(),
                us_per_tick,
                g_ticks == 0 ? 0.0
                             : static_cast<double>(g_suspends) / static_cast<double>(g_ticks));
            g_tick_ticks = 0;
            g_ticks = g_suspends = 0;
            for (std::size_t i = 0; i < busy.size() && i < 16; ++i) {
                const Agg    &a = per[busy[i].second];
                const Thread &t = g_threads[busy[i].second];
                log::get()->info("Sampler:  busy {:4.1f}% {}", 100.0 * a.ran / a.n, thread_name(t));
                if (i < 6) {
                    // Exact leaf addresses while running: few distinct ones
                    // with most of the time means a spin-wait, not work.
                    std::map<std::string, int> places;
                    for (const auto &[rip, c] : a.rips) {
                        places[where_exact(rip)] += c;
                    }
                    std::string at;
                    for (const auto &[c, name] : top(places, 5)) {
                        at += std::format("{}{} {:.0f}%", at.empty() ? "" : ", ", name,
                                          100.0 * c / a.ran);
                    }
                    log::get()->info("Sampler:    {} distinct leaf addresses; at {}",
                                     a.rips.size(), at);
                    for (const auto &[c, sig] : top(a.sigs, 3)) {
                        log::get()->info("Sampler:    {:5.1f}% of its busy time: {}",
                                         100.0 * c / a.ran,
                                         chain_text(sig));
                    }
                }
            }
        }

        void drain() {
            std::vector<Window> windows;
            {
                const std::scoped_lock lock(g_queue_mutex);
                windows.swap(g_queue);
            }
            for (const Window &w : windows) {
                if (w.spike) {
                    report_spike(w);
                } else {
                    report_summary(w);
                }
            }
        }

        DWORD WINAPI run(void * /*unused*/) {
            if (!find_game_module()) {
                log::get()->warn("Sampler: game module not found, not sampling");
                return 0;
            }
            g_ring.resize(ring_size);
            {
                const std::int64_t  q0 = qpc();
                const std::uint64_t c0 = __rdtsc();
                Sleep(50);
                const double cycles_per_ms =
                    static_cast<double>(__rdtsc() - c0) / to_ms(qpc() - q0);
                g_ran_threshold = static_cast<ULONG64>(cycles_per_ms * 0.05); // 50 us
            }
            const DWORD main_tid = find_main_thread();

            HANDLE timer = CreateWaitableTimerExW(nullptr,
                                                  nullptr,
                                                  CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                  TIMER_ALL_ACCESS);
            if (timer == nullptr) {
                timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
                timeBeginPeriod(1);
            }
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

            bool         announced    = false;
            std::int64_t last_refresh = 0;
            for (;;) {
                if (!registry().enabled<game::FrameStatsHook>() ||
                    !registry().config<game::FrameStatsHook>().sampler.get() ||
                    g_present_tid.load(std::memory_order_relaxed) == 0) {
                    Sleep(100);
                    continue;
                }
                const std::int64_t now = qpc();
                if (to_ms(now - last_refresh) >= 500.0) {
                    refresh_threads(main_tid);
                    last_refresh = now;
                    if (!announced) {
                        announced = true;
                        log::get()->info("Sampler: sampling {} threads (main thread {})",
                                         g_threads.size(),
                                         main_tid);
                    }
                }
                tick();
                drain();

                LARGE_INTEGER due {};
                due.QuadPart = -10000; // 1 ms
                if (timer != nullptr &&
                    SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) != FALSE) {
                    WaitForSingleObject(timer, 10);
                } else {
                    Sleep(1);
                }
            }
        }
    } // namespace

    void start(int top_n) {
        if (g_started.exchange(true)) {
            return;
        }
        g_top_n = std::clamp(top_n, 1, 20);
        if (HANDLE t = CreateThread(nullptr, 0, &run, nullptr, 0, nullptr)) {
            CloseHandle(t);
        } else {
            log::get()->warn("Sampler: could not start its thread");
        }
    }

    void set_present_thread(unsigned long tid) {
        g_present_tid.store(tid, std::memory_order_relaxed);
    }

    void queue(std::int64_t t0, std::int64_t t1, double ms, bool spike) {
        if (!g_started.load(std::memory_order_relaxed) ||
            !registry().enabled<game::FrameStatsHook>() ||
            !registry().config<game::FrameStatsHook>().sampler.get()) {
            return;
        }
        const std::scoped_lock lock(g_queue_mutex);
        if (g_queue.size() < 64) {
            g_queue.push_back({t0, t1, ms, spike});
        }
    }
} // namespace hooks::frame_stats::sampler
