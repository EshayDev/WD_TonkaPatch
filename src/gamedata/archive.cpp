#include "gamedata/archive.hpp"

#include <cstdlib>
#include <cstring>

#include <algorithm>

#include <Windows.h>

#include <fdi.h>

namespace gamedata {
    namespace {
        constexpr std::uint32_t k_fat_magic   = 0x46415433;
        constexpr std::uint32_t k_fat_version = 8;
        constexpr std::uint32_t k_fat_flags   = 0x00320504;

        struct Handle {
            HANDLE h = INVALID_HANDLE_VALUE;
            explicit Handle(const std::filesystem::path &path)
                : h(CreateFileW(path.c_str(),
                                GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr,
                                OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL,
                                nullptr)) {
                if (h == INVALID_HANDLE_VALUE) {
                    throw Error("Cannot open " + path.string());
                }
            }
            Handle(const Handle &)                     = delete;
            auto operator=(const Handle &) -> Handle & = delete;
            ~Handle() {
                CloseHandle(h);
            }
        };

        void read_exact(HANDLE h, std::uint8_t *out, std::size_t size) {
            while (size > 0) {
                DWORD      got   = 0;
                const auto chunk = static_cast<DWORD>(std::min<std::size_t>(size, 1U << 30));
                if (ReadFile(h, out, chunk, &got, nullptr) == FALSE || got == 0) {
                    throw Error("Truncated read");
                }
                out += got;
                size -= got;
            }
        }

        auto be32(const std::uint8_t *p) -> std::uint32_t {
            return (std::uint32_t {p[0]} << 24) | (std::uint32_t {p[1]} << 16) |
                   (std::uint32_t {p[2]} << 8) | p[3];
        }
        auto be16(const std::uint8_t *p) -> std::uint32_t {
            return (std::uint32_t {p[0]} << 8) | p[1];
        }

        // Windows' cabinet decoder reads one in-memory CAB per XMem chunk.
        struct MemoryFile {
            Bytes data;
            long  position = 0;
        };
        thread_local MemoryFile *g_input = nullptr;

        auto DIAMONDAPI cab_alloc(ULONG size) -> void * {
            return std::malloc(size);
        }
        void DIAMONDAPI cab_free(void *p) {
            std::free(p);
        }
        auto DIAMONDAPI cab_open(char *, int, int) -> INT_PTR {
            g_input->position = 0;
            return reinterpret_cast<INT_PTR>(g_input);
        }
        auto DIAMONDAPI cab_read(INT_PTR handle, void *buffer, UINT size) -> UINT {
            auto      &file  = *reinterpret_cast<MemoryFile *>(handle);
            const auto count = std::min<std::size_t>(size, file.data.size() - file.position);
            std::memcpy(buffer, file.data.data() + file.position, count);
            file.position += static_cast<long>(count);
            return static_cast<UINT>(count);
        }
        auto DIAMONDAPI cab_write(INT_PTR handle, void *buffer, UINT size) -> UINT {
            auto       &file  = *reinterpret_cast<MemoryFile *>(handle);
            const auto *bytes = static_cast<const std::uint8_t *>(buffer);
            file.data.insert(file.data.end(), bytes, bytes + size);
            return size;
        }
        auto DIAMONDAPI cab_close(INT_PTR) -> int {
            return 0;
        }
        auto DIAMONDAPI cab_seek(INT_PTR handle, long offset, int origin) -> long {
            auto      &file = *reinterpret_cast<MemoryFile *>(handle);
            const long base = origin == SEEK_SET   ? 0
                              : origin == SEEK_CUR ? file.position
                                                   : static_cast<long>(file.data.size());
            const auto at   = static_cast<std::int64_t>(base) + offset;
            if (at < 0 || at > static_cast<std::int64_t>(file.data.size())) {
                return -1;
            }
            file.position = static_cast<long>(at);
            return file.position;
        }
        auto DIAMONDAPI cab_notify(FDINOTIFICATIONTYPE type, PFDINOTIFICATION info) -> INT_PTR {
            if (type == fdintCOPY_FILE) {
                return reinterpret_cast<INT_PTR>(info->pv);
            }
            return type == fdintCLOSE_FILE_INFO ? TRUE : 0;
        }

        void put16(Bytes &b, std::size_t at, std::uint32_t v) {
            b[at]     = static_cast<std::uint8_t>(v);
            b[at + 1] = static_cast<std::uint8_t>(v >> 8);
        }

        // One XMem chunk: `blocks` are CFDATA records (header + LZX bytes).
        auto decode_chunk(const Bytes &blocks, std::uint32_t count, std::uint32_t goal) -> Bytes {
            MemoryFile input;
            // CFHEADER (36), CFFOLDER (8), CFFILE (16 + name "c\0").
            input.data.assign(62, 0);
            auto &cab = input.data;
            std::memcpy(cab.data(), "MSCF", 4);
            put_u32(cab, 8, static_cast<std::uint32_t>(62 + blocks.size()));
            put_u32(cab, 16, 44); // file table
            cab[24] = 3;          // CAB 1.3
            cab[25] = 1;
            cab[26] = 1; // one folder
            cab[28] = 1; // one file
            put_u32(cab, 36, 62);
            put16(cab, 40, count);
            put16(cab, 42, 0x0F03); // LZX, 2^15 window
            put_u32(cab, 44, goal);
            cab[60] = 'c';
            cab.insert(cab.end(), blocks.begin(), blocks.end());

            ERF        error {};
            const auto fdi = FDICreate(&cab_alloc,
                                       &cab_free,
                                       &cab_open,
                                       &cab_read,
                                       &cab_write,
                                       &cab_close,
                                       &cab_seek,
                                       cpuUNKNOWN,
                                       &error);
            if (fdi == nullptr) {
                throw Error("FDICreate failed");
            }
            MemoryFile output;
            output.data.reserve(goal);
            auto *previous = g_input;
            g_input        = &input;
            char       name[] = "chunk.cab";
            char       dir[]  = "";
            const bool ok     = FDICopy(fdi, name, dir, 0, &cab_notify, nullptr, &output) != FALSE;
            g_input           = previous;
            FDIDestroy(fdi);
            if (!ok || output.data.size() != goal) {
                throw Error("Could not decode an XMem chunk");
            }
            return std::move(output.data);
        }
    } // namespace

    auto read_file(const std::filesystem::path &path) -> Bytes {
        Handle        file(path);
        LARGE_INTEGER size {};
        if (GetFileSizeEx(file.h, &size) == FALSE || size.QuadPart > (1LL << 31)) {
            throw Error("Cannot size " + path.string());
        }
        Bytes out(static_cast<std::size_t>(size.QuadPart));
        read_exact(file.h, out.data(), out.size());
        return out;
    }

    auto read_range(const std::filesystem::path &path, std::uint64_t offset, std::uint32_t size)
        -> Bytes {
        Handle        file(path);
        LARGE_INTEGER at {};
        at.QuadPart = static_cast<LONGLONG>(offset);
        if (SetFilePointerEx(file.h, at, nullptr, FILE_BEGIN) == FALSE) {
            throw Error("Cannot seek " + path.string());
        }
        Bytes out(size);
        read_exact(file.h, out.data(), out.size());
        return out;
    }

    Archive::Archive(std::filesystem::path fat) : path_(std::move(fat)) {
        const auto data = read_file(path_);
        if (data.size() < 16 || u32(data, 0) != k_fat_magic || u32(data, 4) != k_fat_version ||
            u32(data, 8) != k_fat_flags) {
            throw Error("Expected a Watch_Dogs PC FAT8 archive: " + path_.string());
        }
        flags_            = u32(data, 8);
        const auto count  = u32(data, 12);
        const auto tables = 16 + std::size_t {count} * 16;
        if (tables > data.size()) {
            throw Error("Truncated FAT: " + path_.string());
        }
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto at  = 16 + std::size_t {i} * 16;
            const auto key = u32(data, at);
            const auto b   = u32(data, at + 4);
            const auto c   = u32(data, at + 8);
            const auto d   = u32(data, at + 12);
            Entry      e;
            e.offset = (std::uint64_t {d} << 3) | (c >> 29);
            e.size   = c & 0x1FFFFFFF;
            e.usize  = b >> 3;
            e.scheme = b & 7;
            if (!entries_.emplace(key, e).second) {
                throw Error("Duplicate archive path hash");
            }
        }
        trailer_.assign(data.begin() + static_cast<std::ptrdiff_t>(tables), data.end());
        if (trailer_ != Bytes(4, 0)) {
            throw Error("Unsupported FAT localization trailer");
        }
    }

    auto Archive::read(std::string_view name) const -> std::optional<Bytes> {
        const auto it = entries_.find(path_hash(name));
        if (it == entries_.end()) {
            return std::nullopt;
        }
        const auto &e = it->second;
        auto data = read_range(std::filesystem::path(path_).replace_extension(".dat"), e.offset, e.size);
        if (e.scheme == 0) {
            return data;
        }
        if (e.scheme != 3) {
            throw Error("Unsupported compression scheme");
        }
        return decode_xmem(data, e.usize);
    }

    auto decode_xmem(std::span<const std::uint8_t> data, std::uint32_t expected) -> Bytes {
        if (data.size() < 48) {
            throw Error("Truncated XMem stream");
        }
        const auto *h = data.data();
        // Header: magic, version, 0, 0, window, chunk, total (u64), u64, max out, max in.
        const auto total_high = be32(h + 24);
        const auto total      = be32(h + 28);
        if (be32(h) != 0x0FF512EE || be32(h + 4) != 0x01030000 || be32(h + 8) != 0 ||
            be32(h + 12) != 0 || be32(h + 16) != 32768 || total_high != 0 || total != expected) {
            throw Error("Unsupported XMem stream");
        }
        const auto max_out = be32(h + 40);
        Bytes      output;
        output.reserve(total);
        std::size_t pos = 48;
        while (output.size() < total) {
            if (pos + 4 > data.size()) {
                throw Error("Truncated XMem chunk");
            }
            const auto size = be32(h + pos);
            pos += 4;
            if (pos + size > data.size()) {
                throw Error("Truncated XMem chunk");
            }
            const auto *stream = h + pos;
            pos += size;
            std::size_t   cursor   = 0;
            std::uint32_t produced = 0;
            std::uint32_t count    = 0;
            Bytes         blocks;
            const auto    goal =
                std::min<std::uint32_t>(max_out, total - static_cast<std::uint32_t>(output.size()));
            while (produced < goal) {
                if (cursor + 5 > size) {
                    throw Error("Malformed XMem chunk");
                }
                std::uint32_t outsize = 32768;
                std::uint32_t insize  = 0;
                if (stream[cursor] == 255) {
                    outsize = be16(stream + cursor + 1);
                    insize  = be16(stream + cursor + 3);
                    cursor += 5;
                } else {
                    insize = be16(stream + cursor);
                    cursor += 2;
                }
                if (cursor + insize > size) {
                    throw Error("Malformed XMem chunk");
                }
                const auto at = blocks.size();
                blocks.resize(at + 8, 0); // CFDATA: checksum 0, compressed, uncompressed
                put16(blocks, at + 4, insize);
                put16(blocks, at + 6, outsize);
                blocks.insert(blocks.end(), stream + cursor, stream + cursor + insize);
                cursor += insize;
                produced += outsize;
                ++count;
            }
            if (produced != goal ||
                std::any_of(stream + cursor, stream + size, [](auto b) { return b != 0; })) {
                throw Error("Malformed XMem chunk");
            }
            const auto decoded = decode_chunk(blocks, count, goal);
            output.insert(output.end(), decoded.begin(), decoded.end());
        }
        if (pos != data.size()) {
            throw Error("Unconsumed XMem data");
        }
        return output;
    }
} // namespace gamedata
