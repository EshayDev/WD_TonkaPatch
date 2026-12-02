#pragma once

#include <cstdint>

#include <array>
#include <filesystem>
#include <optional>

#include <Windows.h>

namespace hooks::cursor_image {
    struct Image {
        // The game's 64 x 64 BC3 texture, decoded to premultiplied BGRA.
        std::array<std::uint32_t, 64 * 64> pixels;
    };

    // Reads only wd_pc_mousecursor.xbt from common.fat/common.dat.
    auto load(const std::filesystem::path &data_directory) -> std::optional<Image>;

    // Caller owns the returned cursor. Size follows the Fire UI stage scale.
    auto create(const Image &image, int size) -> HCURSOR;
} // namespace hooks::cursor_image
