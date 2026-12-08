#include "hooks/online_disconnect.hpp"

#include <cstddef>
#include <cstring>

#include <WinSock2.h>
#include <WS2tcpip.h>
#include <algorithm>
#include <atomic>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp"

#include "hooks/gameplay_update.hpp"
#include "hooks/hooks.hpp"
#include "mem/hook.hpp"
#include "mem/inline_hook.hpp"

namespace hooks::online_disconnect {
    namespace {
        using Tag                                  = game::OnlineDisconnectHook;
        constexpr std::uint64_t    kInterruptionMs = 7000;
        std::atomic<bool>          g_ready {false};
        std::atomic<std::uint64_t> g_until {0};
        bool                       g_key_down = false;
        int                        g_last_key = VK_F10;
        safetyhook::InlineHook     g_send_hook, g_wsa_send_hook, g_receive_hook;
        mem::MidHook               g_receive_complete_hook;

        using Send         = decltype(&sendto);
        using WsaSend      = decltype(&WSASendTo);
        using Receive      = decltype(&recvfrom);
        Send    g_send     = nullptr;
        WsaSend g_wsa_send = nullptr;
        Receive g_receive  = nullptr;

        auto interrupted() -> bool {
            const auto until = g_until.load(std::memory_order_relaxed);
            return until != 0 && registry().enabled<Tag>() && GetTickCount64() < until;
        }

        auto session_socket(SOCKET socket) -> bool {
            // Match the reference mod's local UDP ports, in this process only.
            // Keep unrelated traffic (including Ubisoft's TCP connection) alone.
            const int        previous_error = WSAGetLastError();
            sockaddr_storage address {};
            int              address_size = sizeof(address);
            int              type         = 0;
            int              type_size    = sizeof(type);
            bool             match        = false;
            if (getsockname(socket, reinterpret_cast<sockaddr *>(&address), &address_size) == 0 &&
                getsockopt(socket,
                           SOL_SOCKET,
                           SO_TYPE,
                           reinterpret_cast<char *>(&type),
                           &type_size) == 0 &&
                type == SOCK_DGRAM) {
                unsigned port = 0;
                if (address.ss_family == AF_INET) {
                    port = ntohs(reinterpret_cast<const sockaddr_in *>(&address)->sin_port);
                } else if (address.ss_family == AF_INET6) {
                    port = ntohs(reinterpret_cast<const sockaddr_in6 *>(&address)->sin6_port);
                }
                match = port == 9000 || port == 9103;
            }
            WSASetLastError(previous_error);
            return match;
        }

        auto WSAAPI detour_send(SOCKET          socket,
                                const char     *buffer,
                                int             length,
                                int             flags,
                                const sockaddr *address,
                                int             address_size) -> int {
            if (interrupted() && session_socket(socket)) {
                WSASetLastError(WSAENETUNREACH);
                return SOCKET_ERROR;
            }
            return g_send(socket, buffer, length, flags, address, address_size);
        }

        auto WSAAPI detour_wsa_send(SOCKET                             socket,
                                    LPWSABUF                           buffers,
                                    DWORD                              count,
                                    LPDWORD                            sent,
                                    DWORD                              flags,
                                    const sockaddr                    *address,
                                    int                                address_size,
                                    LPWSAOVERLAPPED                    overlapped,
                                    LPWSAOVERLAPPED_COMPLETION_ROUTINE completion) -> int {
            if (interrupted() && session_socket(socket)) {
                // Fail before posting any I/O. The engine handles this normal
                // Winsock error itself; no invented asynchronous completions.
                WSASetLastError(WSAENETUNREACH);
                return SOCKET_ERROR;
            }
            return g_wsa_send(socket,
                              buffers,
                              count,
                              sent,
                              flags,
                              address,
                              address_size,
                              overlapped,
                              completion);
        }

        auto WSAAPI detour_receive(SOCKET    socket,
                                   char     *buffer,
                                   int       length,
                                   int       flags,
                                   sockaddr *address,
                                   int      *address_size) -> int {
            const int received = g_receive(socket, buffer, length, flags, address, address_size);
            if (received >= 0 && interrupted() && session_socket(socket)) {
                // Consume the datagram but report no available packet.
                WSASetLastError(WSAEWOULDBLOCK);
                return SOCKET_ERROR;
            }
            return received;
        }

        struct ReceiveComplete {
            static constexpr std::string_view name = "OnlineDisconnect";
            void                              operator()(mem::Registers &regs) const {
                if (!interrupted()) {
                    return;
                }
                // Socket::receive completion, after WSAGetOverlappedResult:
                // rbx = socket object (SOCKET at +90h), rax = receive request.
                // Zero its byte count so the original code releases the packet
                // normally. This also handles reads posted before the hotkey.
                const auto socket = *reinterpret_cast<const SOCKET *>(regs.rbx + 0x90);
                if (session_socket(socket)) {
                    *reinterpret_cast<DWORD *>(regs.rax + 0x0C) = 0;
                }
            }
        };

        using Portal = char (*)(std::uint8_t *, int *, int *, int *, int);
        using Victim = bool (*)(const std::uint8_t *);

        std::atomic<bool>           g_online {true};
        safetyhook::InlineHook      g_portal_hook;
        Victim                      g_victim        = nullptr;
        const std::uint8_t *const  *g_session       = nullptr;
        const std::uintptr_t       *g_session_peers = nullptr;
        std::uint64_t               g_next_poll     = 0;
        unsigned                    g_victim_polls  = 0;

        auto offline() -> bool {
            return !g_online.load(std::memory_order_relaxed) && registry().enabled<Tag>();
        }

        // Reasons the player can't start an online contract, be suggested one,
        // or be invaded (0 = none). The game tells Ubisoft's matchmaking about
        // the last two itself, just as when a mission blocks invasions. The
        // online invasions option is never read or written here, so notoriety
        // isn't reset. Starting a contract yourself still works.
        auto detour_portal(std::uint8_t *service, int *any, int *suggest, int *invade, int mode)
            -> char {
            const auto result = g_portal_hook.call<char>(service, any, suggest, invade, mode);
            if (offline()) {
                if (*suggest == 0) {
                    *suggest = 24; // PortalsDisabled
                }
                if (*invade == 0) {
                    *invade = 9; // invasion cooldown
                }
            }
            return result;
        }

        // Engine wide string: a pointer to a shared, reference-counted buffer.
        struct WideText {
            std::int32_t  references;
            std::uint64_t length;
            std::uint64_t capacity;
            wchar_t       text[80];
        };
        static_assert(offsetof(WideText, text) == 24);

        struct MessageParams {
            std::int64_t  a = -1;
            void         *text_a = nullptr;
            std::int32_t  b = -1;
            void         *text_b = nullptr;
            std::int32_t  c = -1, d = -1;
            void         *text_c = nullptr;
            std::int32_t  e = -1, f = 0;
        };
        static_assert(sizeof(MessageParams) == 56);

        using Message =
            char (*)(const std::uint32_t *, WideText **, float, bool, const MessageParams *);
        Message g_message = nullptr;

        void show(std::wstring_view text) {
            if (!g_message) {
                return;
            }
            // Static with a huge reference count: the game must never free it.
            static WideText buffer;
            buffer.references = 0x40000000;
            buffer.length     = std::min<std::size_t>(text.size(), 79);
            buffer.capacity   = 79;
            std::memcpy(buffer.text, text.data(), buffer.length * sizeof(wchar_t));
            buffer.text[buffer.length] = 0;
            auto                   *string = &buffer;
            constexpr std::uint32_t app    = 0xB1E4BEC9; // CRC of CPDAMessageApplication
            const MessageParams     params;
            g_message(&app, &string, 5.0F, false, &params);
        }

        void interrupt(std::uint64_t now) {
            g_until.store(now + kInterruptionMs, std::memory_order_relaxed);
            log::get()->info("OnlineDisconnect: interrupting session traffic for 7 seconds");
        }

        void poll_invasion(std::uint64_t now) {
            if (!g_victim || now < g_next_poll) {
                return;
            }
            g_next_poll         = now + 250;
            const auto *session = *g_session;
            if (!session || *g_session_peers == 0 || !g_victim(session)) {
                g_victim_polls = 0;
                return;
            }
            // Two polls in a row, so a session that is closing doesn't count.
            if (++g_victim_polls == 2) {
                log::get()->info("OnlineDisconnect: another player joined the session");
                if (offline()) {
                    interrupt(now); // matched before the server heard we're off
                } else if (registry().config<Tag>().invasion_alert.get()) {
                    show(L"A fixer is invading your game");
                }
            }
        }

        auto foreground() -> bool {
            DWORD pid = 0;
            GetWindowThreadProcessId(GetForegroundWindow(), &pid);
            return pid == GetCurrentProcessId();
        }
    } // namespace

    void update(std::uint64_t now) {
        if (!g_ready.load(std::memory_order_acquire)) {
            return;
        }
        const bool enabled = registry().enabled<Tag>();
        const auto until   = g_until.load(std::memory_order_relaxed);
        if (until != 0 && (!enabled || now >= until)) {
            g_until.store(0, std::memory_order_relaxed);
            log::get()->info("OnlineDisconnect: session traffic restored");
        }
        const int  key     = registry().config<Tag>().hotkey.get();
        const bool down    = key != 0 && (GetAsyncKeyState(key) & 0x8000) != 0;
        const bool pressed = down && !g_key_down && key == g_last_key;
        g_key_down         = down;
        g_last_key         = key;
        if (!enabled) {
            return;
        }
        if (pressed && foreground()) {
            if (!g_portal_hook) {
                // No matchmaking hook on this build: keep the plain disconnect.
                if (g_until.load(std::memory_order_relaxed) == 0) {
                    interrupt(now);
                }
            } else {
                const bool online = !g_online.load(std::memory_order_relaxed);
                g_online.store(online, std::memory_order_relaxed);
                log::get()->info("OnlineDisconnect: online {}", online ? "on" : "off");
                show(online ? L"Online: ON" : L"Online: OFF");
                if (!online) {
                    interrupt(now);
                }
            }
        }
        poll_invasion(now);
    }
} // namespace hooks::online_disconnect

namespace hooks {
    auto HookTraits<game::OnlineDisconnectHook>::install(const Addrs &addrs) -> bool {
        using namespace online_disconnect;
        const auto winsock = LoadLibraryW(L"ws2_32.dll");
        if (winsock == nullptr) {
            return false;
        }
        auto send     = safetyhook::InlineHook::create(GetProcAddress(winsock, "sendto"),
                                                       &detour_send,
                                                       safetyhook::InlineHook::StartDisabled);
        auto wsa_send = safetyhook::InlineHook::create(GetProcAddress(winsock, "WSASendTo"),
                                                       &detour_wsa_send,
                                                       safetyhook::InlineHook::StartDisabled);
        auto receive  = safetyhook::InlineHook::create(GetProcAddress(winsock, "recvfrom"),
                                                       &detour_receive,
                                                       safetyhook::InlineHook::StartDisabled);
        if (!send || !wsa_send || !receive) {
            log::get()->error("OnlineDisconnect: could not hook the session socket calls");
            return false;
        }
        g_send_hook     = std::move(*send);
        g_wsa_send_hook = std::move(*wsa_send);
        g_receive_hook  = std::move(*receive);
        g_send          = g_send_hook.original<Send>();
        g_wsa_send      = g_wsa_send_hook.original<WsaSend>();
        g_receive       = g_receive_hook.original<Receive>();
        if (!g_send_hook.enable() || !g_wsa_send_hook.enable() || !g_receive_hook.enable()) {
            g_send_hook     = {};
            g_wsa_send_hook = {};
            g_receive_hook  = {};
            return false;
        }
        auto completion = mem::make_hook<ReceiveComplete>(*addrs.udp_receive_complete);
        if (!completion || !gameplay_update::install(*addrs.gameplay_update)) {
            g_send_hook     = {};
            g_wsa_send_hook = {};
            g_receive_hook  = {};
            return false;
        }
        g_receive_complete_hook = std::move(*completion);
        if (!addrs.portal_availability ||
            !mem::arm_inline(g_portal_hook,
                             reinterpret_cast<void *>(*addrs.portal_availability),
                             reinterpret_cast<void *>(&detour_portal))) {
            log::get()->warn("OnlineDisconnect: the hotkey can only leave sessions on this build");
        }
        g_message = reinterpret_cast<Message>(addrs.phone_message.value_or(0));
        if (addrs.invasion_victim && addrs.reward_session_state) {
            const auto rip_target = [](std::uintptr_t instruction) {
                std::int32_t displacement;
                std::memcpy(&displacement, reinterpret_cast<const void *>(instruction + 3), 4);
                return instruction + 7 + displacement;
            };
            g_session =
                reinterpret_cast<decltype(g_session)>(rip_target(*addrs.reward_session_state));
            // mov rcx,[rip+...]: the network session service the check asks.
            g_session_peers = reinterpret_cast<const std::uintptr_t *>(
                rip_target(*addrs.invasion_victim + 0x17));
            g_victim = reinterpret_cast<Victim>(*addrs.invasion_victim);
        }
        g_ready.store(true, std::memory_order_release);
        log::get()->info("OnlineDisconnect: hotkey enabled (local UDP ports 9000/9103)");
        return true;
    }
} // namespace hooks
