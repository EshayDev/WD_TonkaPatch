#pragma once

#include <cstdint>

#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include "gamedata/format.hpp"

// Compiled Domino scripts: Lua 5.1 bytecode with 4-byte float numbers and
// 8-byte size_t. Round-trips byte for byte. A C++ port of tools/lua_bytecode.py.
namespace gamedata::lua {
    // nil, boolean, number or string (strings without the trailing NUL).
    using Constant = std::variant<std::monostate, bool, float, std::string>;

    struct LocVar {
        std::optional<std::string> name;
        std::int32_t               start = 0;
        std::int32_t               end   = 0;
    };

    struct Proto {
        std::optional<std::string>              source;
        std::int32_t                            line      = 0;
        std::int32_t                            last_line = 0;
        std::uint8_t                            upvalues  = 0;
        std::uint8_t                            params    = 0;
        std::uint8_t                            vararg    = 0;
        std::uint8_t                            max_stack = 0;
        std::vector<std::uint32_t>              code;
        std::vector<Constant>                   constants;
        std::vector<Proto>                      protos;
        std::vector<std::int32_t>               line_info;
        std::vector<LocVar>                     locals;
        std::vector<std::optional<std::string>> upvalue_names;
    };

    auto load(std::span<const std::uint8_t> data) -> Proto;
    auto save(const Proto &main) -> Bytes;

    // The prototype the main chunk assigns to export.<name>, or Error.
    auto export_function(Proto &main, std::string_view name) -> Proto &;

    // Inserts `if self.<entity> then <function>(self.<entity>, args...) end`
    // right after a stock handler's leading `self = self._graph`.
    void add_entity_call(Proto &handler, std::string_view function, std::string_view entity,
                         std::span<const float> args);
} // namespace gamedata::lua
