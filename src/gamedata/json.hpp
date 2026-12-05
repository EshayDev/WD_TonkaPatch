#pragma once

#include <cstdint>

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

// Minimal JSON reader for the data specs embedded in this plugin
// (data/*.json). Objects keep their key order.
namespace gamedata::json {
    struct Value;
    using Object = std::vector<std::pair<std::string, Value>>;
    using Array  = std::vector<Value>;

    struct Value {
        std::variant<std::nullptr_t, bool, double, std::uint64_t, std::string, std::shared_ptr<Array>,
                     std::shared_ptr<Object>>
            v;

        [[nodiscard]] auto operator[](std::string_view key) const -> const Value &;
        [[nodiscard]] auto operator[](std::size_t index) const -> const Value &;
        [[nodiscard]] auto has(std::string_view key) const -> bool;
        [[nodiscard]] auto object() const -> const Object &;
        [[nodiscard]] auto array() const -> const Array &;
        [[nodiscard]] auto str() const -> const std::string &;
        [[nodiscard]] auto number() const -> double;
        [[nodiscard]] auto integer() const -> std::uint64_t; // exact, for 64-bit IDs
        [[nodiscard]] auto size() const -> std::size_t {
            return array().size();
        }
    };

    auto parse(std::string_view text) -> Value;
} // namespace gamedata::json
