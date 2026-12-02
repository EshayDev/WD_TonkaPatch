#include "hooks/cursor_image.hpp"

#include <cstdlib>
#include <cstring>

#include <algorithm>
#include <fdi.h>
#include <fstream>
#include <span>
#include <vector>

namespace hooks::cursor_image {
    namespace {
        using Bytes = std::vector<std::uint8_t>;

        auto u32(const std::uint8_t *p) -> std::uint32_t {
            std::uint32_t value;
            std::memcpy(&value, p, sizeof(value));
            return value;
        }

        auto be32(const std::uint8_t *p) -> std::uint32_t {
            return (std::uint32_t {p[0]} << 24) | (std::uint32_t {p[1]} << 16) |
                   (std::uint32_t {p[2]} << 8) | p[3];
        }

        // XMemCompress wraps LZX blocks. Present the one small cursor block as
        // an in-memory CAB so Windows' cabinet decoder can read it. No temporary
        // files, bundled image, or additional compression library is needed.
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
            auto &file = *reinterpret_cast<MemoryFile *>(handle);
            if (file.data.size() + size > 0x8000) {
                return static_cast<UINT>(-1);
            }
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

        auto unpack(std::span<const std::uint8_t> packed, std::uint32_t size) -> Bytes {
            // The shipped cursor fits in one 32 KiB LZX window and one chunk.
            if (packed.size() < 62 || be32(packed.data()) != 0x0FF512EE ||
                be32(packed.data() + 4) != 0x01030000 || be32(packed.data() + 16) != 0x8000 ||
                be32(packed.data() + 20) != 0x8000 || be32(packed.data() + 24) != 0 ||
                be32(packed.data() + 28) != size || packed[52] != 0xFF) {
                return {};
            }
            const unsigned output_size = (packed[53] << 8) | packed[54];
            const unsigned input_size  = (packed[55] << 8) | packed[56];
            if (output_size != size || size > 0x8000 || input_size + 57 > packed.size()) {
                return {};
            }
            MemoryFile input;
            // CFHEADER (36), CFFOLDER (8), CFFILE (18: name "c\0"), CFDATA (8).
            input.data.resize(70 + input_size);
            auto      *cab   = input.data.data();
            const auto put32 = [&](int at, std::uint32_t value) {
                std::memcpy(cab + at, &value, sizeof(value));
            };
            std::memcpy(cab, "MSCF", 4);
            put32(8, static_cast<std::uint32_t>(input.data.size()));
            put32(16, 44); // file table
            cab[24] = 3;   // CAB 1.3
            cab[25] = 1;
            cab[26] = 1;   // one folder
            cab[28] = 1;   // one file
            put32(36, 62); // folder's first CFDATA
            cab[40] = 1;   // one block
            cab[42] = 3;   // LZX
            cab[43] = 15;  // 2^15 window
            put32(44, size);
            cab[60] = 'c';
            cab[66] = static_cast<std::uint8_t>(input_size);
            cab[67] = static_cast<std::uint8_t>(input_size >> 8);
            cab[68] = static_cast<std::uint8_t>(size);
            cab[69] = static_cast<std::uint8_t>(size >> 8);
            std::memcpy(cab + 70, packed.data() + 57, input_size);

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
                return {};
            }
            MemoryFile output;
            auto      *previous = g_input;
            g_input             = &input;
            char       name[]   = "cursor.cab";
            char       path[]   = "";
            const bool ok = FDICopy(fdi, name, path, 0, &cab_notify, nullptr, &output) != FALSE;
            g_input       = previous;
            FDIDestroy(fdi);
            return ok && output.data.size() == size ? std::move(output.data) : Bytes {};
        }

        auto read_texture(const std::filesystem::path &directory) -> Bytes {
            std::ifstream                fat(directory / "common.fat", std::ios::binary);
            std::array<std::uint32_t, 4> header {};
            if (!fat.read(reinterpret_cast<char *>(header.data()), sizeof(header)) ||
                header[0] != 0x46415433 || header[1] != 8 || header[2] != 0x00320504 ||
                header[3] > 1000000) {
                return {};
            }
            // Low 32 bits of Disrupt's case-insensitive FNV-1 name hash:
            // ui\fire\sources\textures\pc\wd_pc_mousecursor.xbt
            constexpr std::uint32_t cursor_hash = 0x4C229F65;
            for (std::uint32_t i = 0; i < header[3]; ++i) {
                std::array<std::uint32_t, 4> entry {};
                if (!fat.read(reinterpret_cast<char *>(entry.data()), sizeof(entry))) {
                    return {};
                }
                if (entry[0] != cursor_hash) {
                    continue;
                }
                const auto size        = entry[1] >> 3;
                const auto compression = entry[1] & 7;
                const auto packed_size = entry[2] & 0x1FFFFFFF;
                const auto offset      = (std::uint64_t {entry[3]} << 3) | (entry[2] >> 29);
                if (packed_size > 0x10000 || size > 0x8000) {
                    return {};
                }
                std::ifstream dat(directory / "common.dat", std::ios::binary);
                Bytes         bytes(packed_size);
                dat.seekg(static_cast<std::streamoff>(offset));
                if (!dat.read(reinterpret_cast<char *>(bytes.data()), bytes.size())) {
                    return {};
                }
                if (compression == 0) {
                    return bytes;
                }
                return compression == 3 ? unpack(bytes, size) : Bytes {};
            }
            return {};
        }

        auto rgb565(unsigned color) -> std::array<unsigned, 3> {
            const unsigned r = (color >> 11) & 31;
            const unsigned g = (color >> 5) & 63;
            const unsigned b = color & 31;
            return {(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)};
        }
    } // namespace

    auto load(const std::filesystem::path &data_directory) -> std::optional<Image> {
        const auto xbt = read_texture(data_directory);
        // TBX v123, 44-byte header followed by DDS + one 64 x 64 DXT5 mip.
        if (xbt.size() < 44 + 128 + 4096 || u32(xbt.data()) != 0x00584254 ||
            u32(xbt.data() + 8) != 44 || u32(xbt.data() + 44) != 0x20534444 ||
            u32(xbt.data() + 56) != 64 || u32(xbt.data() + 60) != 64 ||
            u32(xbt.data() + 128) != 0x35545844) {
            return std::nullopt;
        }
        Image       image {};
        const auto *block = xbt.data() + 44 + 128;
        for (unsigned by = 0; by < 64; by += 4) {
            for (unsigned bx = 0; bx < 64; bx += 4, block += 16) {
                std::array<unsigned, 8> alpha {block[0], block[1]};
                const unsigned          steps = alpha[0] > alpha[1] ? 7 : 5;
                for (unsigned i = 1; i < steps; ++i) {
                    alpha[i + 1] = ((steps - i) * alpha[0] + i * alpha[1]) / steps;
                }
                if (steps == 5) {
                    alpha[6] = 0;
                    alpha[7] = 255;
                }
                std::array<std::array<unsigned, 3>, 4> colors {rgb565(block[8] | (block[9] << 8)),
                                                               rgb565(block[10] |
                                                                      (block[11] << 8))};
                for (unsigned c = 0; c < 3; ++c) {
                    colors[2][c] = (2 * colors[0][c] + colors[1][c]) / 3;
                    colors[3][c] = (colors[0][c] + 2 * colors[1][c]) / 3;
                }
                std::uint64_t alpha_bits = 0;
                for (unsigned i = 0; i < 6; ++i) {
                    alpha_bits |= std::uint64_t {block[2 + i]} << (8 * i);
                }
                auto color_bits = u32(block + 12);
                for (unsigned i = 0; i < 16; ++i, alpha_bits >>= 3, color_bits >>= 2) {
                    const unsigned a   = alpha[alpha_bits & 7];
                    const auto    &rgb = colors[color_bits & 3];
                    image.pixels[(by + i / 4) * 64 + bx + i % 4] =
                        (a << 24) | ((rgb[0] * a / 255) << 16) | ((rgb[1] * a / 255) << 8) |
                        (rgb[2] * a / 255);
                }
            }
        }
        return image;
    }

    auto create(const Image &image, int size) -> HCURSOR {
        if (size < 16 || size > 256) {
            return nullptr;
        }
        BITMAPINFO info {};
        info.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth       = size;
        info.bmiHeader.biHeight      = -size;
        info.bmiHeader.biPlanes      = 1;
        info.bmiHeader.biBitCount    = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void      *bits              = nullptr;
        const auto color = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (color == nullptr) {
            return nullptr;
        }
        auto     *pixels = static_cast<std::uint32_t *>(bits);
        const int stride = ((size + 15) / 16) * 2;
        Bytes     mask_bits(stride * size);
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                const float   sx = std::clamp((x + 0.5f) * 64 / size - 0.5f, 0.0f, 63.0f);
                const float   sy = std::clamp((y + 0.5f) * 64 / size - 0.5f, 0.0f, 63.0f);
                const int     x0 = static_cast<int>(sx), y0 = static_cast<int>(sy);
                const int     x1 = std::min(x0 + 1, 63), y1 = std::min(y0 + 1, 63);
                const float   fx = sx - x0, fy = sy - y0;
                std::uint32_t pixel = 0;
                for (unsigned shift = 0; shift < 32; shift += 8) {
                    const auto sample = [&](int xx, int yy) {
                        return static_cast<float>((image.pixels[yy * 64 + xx] >> shift) & 255);
                    };
                    const float top    = sample(x0, y0) * (1 - fx) + sample(x1, y0) * fx;
                    const float bottom = sample(x0, y1) * (1 - fx) + sample(x1, y1) * fx;
                    pixel |= static_cast<std::uint32_t>(top * (1 - fy) + bottom * fy + 0.5f)
                             << shift;
                }
                pixels[y * size + x] = pixel;
                if ((pixel >> 24) == 0) {
                    mask_bits[y * stride + x / 8] |= 0x80 >> (x % 8);
                }
            }
        }
        const auto mask   = CreateBitmap(size, size, 1, 1, mask_bits.data());
        HCURSOR    cursor = nullptr;
        if (mask != nullptr) {
            // cursor.feu maps the bitmap at 10 twips/pixel with translation
            // (-120, -16): its origin is (12, 1.6) in the 64-pixel texture.
            ICONINFO icon {FALSE,
                           static_cast<DWORD>(MulDiv(12, size, 64)),
                           static_cast<DWORD>(MulDiv(16, size, 640)),
                           mask,
                           color};
            cursor = static_cast<HCURSOR>(CreateIconIndirect(&icon));
            DeleteObject(mask);
        }
        DeleteObject(color);
        return cursor;
    }
} // namespace hooks::cursor_image
