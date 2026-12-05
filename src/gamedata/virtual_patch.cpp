#include "gamedata/virtual_patch.hpp"

#include <cstring>

#include <array>
#include <fstream>

#include <Windows.h>

#include "gamedata/archive.hpp"
#include "gamedata/json.hpp"

namespace gamedata {
    namespace {
        constexpr std::uint32_t k_cache_magic   = 0x44475054; // "TPGD"
        constexpr std::uint32_t k_cache_version = 1;
        // Archives the baseline is read from, highest priority first.
        constexpr std::array<std::string_view, 5> k_sources {"patch1.fat",
                                                             "patch.fat",
                                                             "common.fat",
                                                             "worlds/windy_city/windy_city.fat",
                                                             "videos.fat"};

        struct Fnv {
            std::uint64_t value = 0xCBF29CE484222325ULL;
            void          add(const void *data, std::size_t size) {
                const auto *p = static_cast<const std::uint8_t *>(data);
                for (std::size_t i = 0; i < size; ++i) {
                    value = (value ^ p[i]) * 0x100000001B3ULL;
                }
            }
            void add(std::string_view s) {
                const std::uint64_t n = s.size();
                add(&n, sizeof(n));
                add(s.data(), s.size());
            }
            void add(std::uint64_t n) {
                add(&n, sizeof(n));
            }
        };

        // Anything the result depends on: a game update, another mod's patch1,
        // a different plugin version, spec or feature set all rebuild.
        auto cache_key(const BuildInput &input) -> std::uint64_t {
            Fnv h;
            h.add(input.version);
            for (const auto &name : input.features.names()) {
                h.add(name);
            }
            h.add(input.towers_spec);
            h.add(input.tuning_spec);
            for (const auto source : k_sources) {
                for (const auto *ext : {".fat", ".dat"}) {
                    auto path = input.data_dir / source;
                    path.replace_extension(ext);
                    WIN32_FILE_ATTRIBUTE_DATA attrs {};
                    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attrs) == FALSE) {
                        throw Error("Missing " + path.string());
                    }
                    h.add(path.generic_string());
                    h.add((std::uint64_t {attrs.nFileSizeHigh} << 32) | attrs.nFileSizeLow);
                    h.add((std::uint64_t {attrs.ftLastWriteTime.dwHighDateTime} << 32) |
                          attrs.ftLastWriteTime.dwLowDateTime);
                }
            }
            return h.value;
        }

        struct CacheHeader {
            std::uint32_t magic;
            std::uint32_t version;
            std::uint64_t key;
            std::uint64_t dat_real;
            std::uint64_t tail_at;
            std::uint64_t resources;
            std::uint64_t fat_size;
            std::uint64_t tail_size;
            std::uint64_t checksum; // of fat + tail
        };

        auto checksum(const VirtualPatch &patch) -> std::uint64_t {
            Fnv h;
            h.add(patch.fat.data(), patch.fat.size());
            h.add(patch.tail.data(), patch.tail.size());
            return h.value;
        }

        auto load_cache(const std::filesystem::path &path, std::uint64_t key, VirtualPatch &out)
            -> bool {
            std::ifstream file(path, std::ios::binary);
            CacheHeader   header {};
            if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)) ||
                header.magic != k_cache_magic || header.version != k_cache_version ||
                header.key != key || header.fat_size > (64U << 20) ||
                header.tail_size > (1ULL << 30)) {
                return false;
            }
            out.fat.resize(header.fat_size);
            out.tail.resize(header.tail_size);
            if (!file.read(reinterpret_cast<char *>(out.fat.data()),
                           static_cast<std::streamsize>(out.fat.size())) ||
                !file.read(reinterpret_cast<char *>(out.tail.data()),
                           static_cast<std::streamsize>(out.tail.size()))) {
                return false;
            }
            out.dat_real  = header.dat_real;
            out.tail_at   = header.tail_at;
            out.resources = header.resources;
            return checksum(out) == header.checksum;
        }

        void save_cache(const std::filesystem::path &path, std::uint64_t key,
                        const VirtualPatch &patch) {
            const auto  temp = std::filesystem::path(path).concat(".tmp");
            CacheHeader header {k_cache_magic,
                                k_cache_version,
                                key,
                                patch.dat_real,
                                patch.tail_at,
                                patch.resources,
                                patch.fat.size(),
                                patch.tail.size(),
                                checksum(patch)};
            {
                std::ofstream file(temp, std::ios::binary | std::ios::trunc);
                file.write(reinterpret_cast<const char *>(&header), sizeof(header));
                file.write(reinterpret_cast<const char *>(patch.fat.data()),
                           static_cast<std::streamsize>(patch.fat.size()));
                file.write(reinterpret_cast<const char *>(patch.tail.data()),
                           static_cast<std::streamsize>(patch.tail.size()));
                if (!file) {
                    return; // the cache is an optimization; the build still stands
                }
            }
            MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
        }

        auto disk_size(const std::filesystem::path &path) -> std::uint64_t {
            WIN32_FILE_ATTRIBUTE_DATA attrs {};
            if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attrs) == FALSE) {
                throw Error("Missing " + path.string());
            }
            return (std::uint64_t {attrs.nFileSizeHigh} << 32) | attrs.nFileSizeLow;
        }
    } // namespace

    auto build_virtual_patch(const BuildInput &input) -> VirtualPatch {
        const auto   key = cache_key(input);
        VirtualPatch patch;
        if (load_cache(input.cache, key, patch)) {
            patch.from_cache = true;
            return patch;
        }
        patch = {};

        std::vector<Archive> sources;
        for (const auto source : k_sources) {
            sources.emplace_back(input.data_dir / source);
        }
        const Reader read = [&](const std::string &name) -> Bytes {
            for (const auto &source : sources) {
                if (auto data = source.read(name)) {
                    return std::move(*data);
                }
            }
            throw Error("Missing baseline resource " + name);
        };
        const auto   towers = json::parse(input.towers_spec);
        const auto   tuning = json::parse(input.tuning_spec);
        Replacements replacements;
        build_edits(input.features, towers, tuning, read, replacements);

        // Real entries stay where they are; edited ones point into the tail.
        const auto &base = sources.front();
        patch.dat_real   = disk_size(std::filesystem::path(base.path()).replace_extension(".dat"));
        // Sector-aligned, so unbuffered reads of the real part never straddle it.
        patch.tail_at    = (patch.dat_real + 4095) & ~std::uint64_t {4095};
        std::map<std::uint32_t, Entry> entries = base.entries();
        for (const auto &[name, data] : replacements) {
            patch.tail.resize((patch.tail.size() + 15) & ~std::size_t {15}, 0);
            Entry e;
            e.offset = patch.tail_at + patch.tail.size();
            e.size   = static_cast<std::uint32_t>(data.size());
            if (data.size() >= (1U << 29)) {
                throw Error("Edited resource too large for a FAT entry");
            }
            patch.tail.insert(patch.tail.end(), data.begin(), data.end());
            entries[path_hash(name)] = e;
        }
        patch.resources = replacements.size();

        patch.fat = le32(0x46415433);
        for (const auto value : {std::uint32_t {8},
                                 base.flags(),
                                 static_cast<std::uint32_t>(entries.size())}) {
            const auto b = le32(value);
            patch.fat.insert(patch.fat.end(), b.begin(), b.end());
        }
        for (const auto &[hash, e] : entries) {
            for (const auto value : {hash,
                                     (e.usize << 3) | e.scheme,
                                     e.size | static_cast<std::uint32_t>((e.offset & 7) << 29),
                                     static_cast<std::uint32_t>(e.offset >> 3)}) {
                const auto b = le32(value);
                patch.fat.insert(patch.fat.end(), b.begin(), b.end());
            }
        }
        patch.fat.insert(patch.fat.end(), base.trailer().begin(), base.trailer().end());

        save_cache(input.cache, key, patch);
        return patch;
    }
} // namespace gamedata
