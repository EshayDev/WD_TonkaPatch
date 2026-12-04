#include "hooks/network_adapter.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstring>

#include <mutex>
#include <string>
#include <utility>

#include "logger.hpp"

#include "hooks/hooks.hpp"
#include <safetyhook.hpp>

namespace hooks {
    namespace {
        using Tag = game::NetworkAdapterHook;

        std::mutex  g_log_mutex;
        std::string g_last_logged;

        // The source address Windows picks for traffic to the internet. A
        // connected UDP socket sends nothing; it only selects the route.
        auto outbound_address(in_addr &out) -> bool {
            const SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (s == INVALID_SOCKET) {
                return false;
            }
            sockaddr_in dst {};
            dst.sin_family = AF_INET;
            dst.sin_port   = htons(53);
            inet_pton(AF_INET, "216.98.48.40", &dst.sin_addr); // the game's own service address
            sockaddr_in local {};
            int         len = sizeof(local);
            const bool  ok =
                connect(s, reinterpret_cast<const sockaddr *>(&dst), sizeof(dst)) == 0 &&
                getsockname(s, reinterpret_cast<sockaddr *>(&local), &len) == 0 &&
                local.sin_addr.s_addr != 0;
            closesocket(s);
            if (ok) {
                out = local.sin_addr;
            }
            return ok;
        }

        auto text(const in_addr &a) -> std::string {
            char buf[INET_ADDRSTRLEN] {};
            inet_ntop(AF_INET, &a, buf, sizeof(buf));
            return buf;
        }

        auto ipv4(addrinfo *node) -> sockaddr_in * {
            if (node == nullptr || node->ai_family != AF_INET || node->ai_addr == nullptr ||
                node->ai_addrlen < sizeof(sockaddr_in)) {
                return nullptr;
            }
            return reinterpret_cast<sockaddr_in *>(node->ai_addr);
        }

        void prefer_outbound(addrinfo *head) {
            sockaddr_in *first = ipv4(head);
            if (first == nullptr) {
                return;
            }
            std::string found;
            for (addrinfo *n = head; n != nullptr; n = n->ai_next) {
                if (const sockaddr_in *a = ipv4(n)) {
                    found += (found.empty() ? "" : ", ") + text(a->sin_addr);
                }
            }

            in_addr     route {};
            std::string outcome;
            if (!outbound_address(route)) {
                outcome = "no internet route found, left unchanged";
            } else {
                sockaddr_in *match = nullptr;
                for (addrinfo *n = head; n != nullptr && match == nullptr; n = n->ai_next) {
                    sockaddr_in *a = ipv4(n);
                    if (a != nullptr && a->sin_addr.s_addr == route.s_addr) {
                        match = a;
                    }
                }
                if (match == nullptr) {
                    outcome = text(route) + " (internet route) not in the list, left unchanged";
                } else if (match == first) {
                    outcome = text(route) + " (internet route) already first";
                } else {
                    // Swap the addresses, not the list nodes: the game frees the
                    // list itself afterwards.
                    std::swap(*first, *match);
                    outcome = text(route) + " (internet route) moved first";
                }
            }

            const std::string line = "lookup gave " + found + "; " + outcome;
            const std::scoped_lock lock(g_log_mutex);
            if (line != g_last_logged) {
                g_last_logged = line;
                log::get()->info("NetworkAdapter: {}", line);
            }
        }

        safetyhook::InlineHook g_getaddrinfo;

        // Whether `node` names this computer, as the game passes it after
        // gethostname. Compared case-insensitively; cached once known.
        auto is_computer_name(const char *node) -> bool {
            static const std::string self = [] {
                char name[256] {};
                return gethostname(name, sizeof(name)) == 0 ? std::string(name) : std::string();
            }();
            return !self.empty() && _stricmp(node, self.c_str()) == 0;
        }

        auto WSAAPI hook_getaddrinfo(PCSTR node, PCSTR service, const ADDRINFOA *hints, PADDRINFOA *result)
            -> INT {
            const INT r = g_getaddrinfo.call<INT>(node, service, hints, result);
            if (r == 0 && result != nullptr && *result != nullptr && node != nullptr &&
                registry().enabled<Tag>() && is_computer_name(node)) {
                prefer_outbound(*result);
            }
            return r;
        }
    } // namespace

    auto HookTraits<Tag>::install(const Addrs & /*addrs*/) -> bool {
        HMODULE ws2 = GetModuleHandleW(L"ws2_32.dll");
        if (ws2 == nullptr) {
            ws2 = LoadLibraryW(L"ws2_32.dll");
        }
        void *target = ws2 != nullptr ? reinterpret_cast<void *>(GetProcAddress(ws2, "getaddrinfo"))
                                      : nullptr;
        if (target == nullptr) {
            log::get()->error("NetworkAdapter: getaddrinfo not found");
            return false;
        }
        auto hook = safetyhook::InlineHook::create(target, reinterpret_cast<void *>(&hook_getaddrinfo));
        if (!hook) {
            log::get()->error("NetworkAdapter: could not hook getaddrinfo");
            return false;
        }
        g_getaddrinfo = std::move(*hook);
        log::get()->info("NetworkAdapter: online LAN address follows the internet route (live toggle)");
        return true;
    }
} // namespace hooks
