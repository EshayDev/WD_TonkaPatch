#include "hooks/online_disconnect.hpp"
#include "registry/parsers.hpp"

#include <Windows.h>
#include <charconv>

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
