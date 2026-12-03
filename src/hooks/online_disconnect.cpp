#include "hooks/online_disconnect.hpp"

#include <cstring>

#include <WinSock2.h>
#include <WS2tcpip.h>
#include <atomic>
#include <charconv>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp"

#include "hooks/gameplay_update.hpp"
#include "hooks/hooks.hpp"
#include "mem/hook.hpp"

namespace hooks {
    auto disconnect_hotkey_parser::operator()(const std::string &text) -> int {
        auto value = detail::trim(text);
        if (detail::ascii_iequal(value, "None") || detail::ascii_iequal(value, "Off")) {
            return 0;
        }
        int key = 0;
        if (!value.empty() && (value.front() == 'F' || value.front() == 'f')) {
            value.remove_prefix(1);
            const auto [end, error] =
                std::from_chars(value.data(), value.data() + value.size(), key);
            return error == std::errc {} && end == value.data() + value.size() && key >= 1 &&
                           key <= 24
                       ? VK_F1 + key - 1
                       : VK_F10;
        }
        int base = 10;
        if (value.starts_with("0x") || value.starts_with("0X")) {
            value.remove_prefix(2);
            base = 16;
        }
        const auto [end, error] =
            std::from_chars(value.data(), value.data() + value.size(), key, base);
        return error == std::errc {} && end == value.data() + value.size() && key >= 0 && key <= 255
                   ? key
                   : VK_F10;
    }
} // namespace hooks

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
        if (enabled && pressed && foreground() && g_until.load(std::memory_order_relaxed) == 0) {
            g_until.store(now + kInterruptionMs, std::memory_order_relaxed);
            log::get()->info("OnlineDisconnect: interrupting session traffic for 7 seconds");
        }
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
        g_ready.store(true, std::memory_order_release);
        log::get()->info("OnlineDisconnect: hotkey enabled (local UDP ports 9000/9103)");
        return true;
    }
} // namespace hooks
