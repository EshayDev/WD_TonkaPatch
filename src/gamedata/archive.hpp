#pragma once

#include <cstdint>

#include <filesystem>
#include <map>
#include <optional>
#include <string_view>

#include "gamedata/format.hpp"

// FAT8 archives (.fat index + .dat data), read-only.
namespace gamedata {
    struct Entry {
        std::uint64_t offset = 0;
        std::uint32_t size   = 0; // stored (packed) size
        std::uint32_t usize  = 0; // unpacked size, 0 when stored
        std::uint32_t scheme = 0; // 0 stored, 3 XMem
    };

    class Archive {
      public:
        explicit Archive(std::filesystem::path fat);

        [[nodiscard]] auto read(std::string_view name) const -> std::optional<Bytes>;
        [[nodiscard]] auto path() const -> const std::filesystem::path & {
            return path_;
        }
        [[nodiscard]] auto entries() const -> const std::map<std::uint32_t, Entry> & {
            return entries_;
        }
        [[nodiscard]] auto flags() const -> std::uint32_t {
            return flags_;
        }
        [[nodiscard]] auto trailer() const -> const Bytes & {
            return trailer_;
        }

      private:
        std::filesystem::path                 path_;
        std::uint32_t                         flags_ = 0;
        std::map<std::uint32_t, Entry>        entries_;
        Bytes                                 trailer_;
    };

    auto read_file(const std::filesystem::path &path) -> Bytes;
    auto read_range(const std::filesystem::path &path, std::uint64_t offset, std::uint32_t size)
        -> Bytes;
    // XMemCompress (LZX) stream, as stored by scheme 3 archive entries.
    auto decode_xmem(std::span<const std::uint8_t> data, std::uint32_t expected) -> Bytes;
} // namespace gamedata
