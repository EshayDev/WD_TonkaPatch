#pragma once

#include <cstdint>

#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Watch_Dogs data formats used by the game-data edits: name hashes and binary
// objects ("nbCF"). A C++ port of tools/watchdogs_data.py; the Python tools
// stay the reference, and their tests compare against this output.
namespace gamedata {
    using Bytes = std::vector<std::uint8_t>;

    struct Error : std::runtime_error {
        using std::runtime_error::runtime_error;
    };

    // zlib CRC-32, the hash of binary-object node and field names.
    auto crc(std::string_view text) -> std::uint32_t;
    // Disrupt's archive name hash (case-insensitive FNV-1, low 32 bits).
    auto path_hash(std::string_view path) -> std::uint32_t;

    auto u32(std::span<const std::uint8_t> data, std::size_t at) -> std::uint32_t;
    void put_u32(Bytes &data, std::size_t at, std::uint32_t value);
    auto le32(std::uint32_t value) -> Bytes;
    auto f32(float value) -> Bytes;
    auto as_f32(const Bytes &value) -> float;
    auto from_hex(std::string_view hex) -> Bytes;
    auto text(std::string_view value) -> Bytes; // with the terminating NUL

    // Return an empty buffer when no stock DLC duplicates need replacing.
    auto sync_entities(const Bytes &stock, const Bytes &mod, const Bytes &dlc,
                       std::size_t &changed) -> Bytes;

    // Fields keep file order: serialization must reproduce it exactly.
    struct Node {
        std::uint32_t                                 name = 0;
        std::vector<std::pair<std::uint32_t, Bytes>> fields;
        std::vector<Node>                             children;

        [[nodiscard]] auto field(std::uint32_t key) const -> const Bytes *;
        auto               field(std::uint32_t key) -> Bytes *;
        [[nodiscard]] auto field(std::string_view key) const -> const Bytes * {
            return field(crc(key));
        }
        auto field(std::string_view key) -> Bytes * {
            return field(crc(key));
        }
        // Replaces in place, or appends a new field.
        void set(std::uint32_t key, Bytes value);
        // The single child with this name, or Error.
        auto child(std::string_view name) -> Node &;
        // NUL-terminated string value, if the field is one.
        [[nodiscard]] auto string(std::string_view key) const -> std::string;

        auto operator==(const Node &other) const -> bool;
    };

    class BinaryObject {
      public:
        explicit BinaryObject(std::span<const std::uint8_t> data);
        [[nodiscard]] auto serialize() const -> Bytes;

        Node root;

      private:
        Bytes         prefix_;
        std::uint16_t format_ = 0;
        std::uint16_t flags_  = 0;
    };
} // namespace gamedata
