#pragma once

#include <d3d11.h>
#include <string_view>

namespace dxr_lab {
    // Projection-compatible, not necessarily people. Require the atlas, a null
    // pixel shader and one instance at draw time. Replace only the Viewport CB.
    inline bool extraSkinCaster(const void *bytes, SIZE_T size) {
        if (!bytes || size < 20)
            return false;
        const std::string_view code(static_cast<const char *>(bytes), size);
        if (!code.starts_with("DXBC"))
            return false;
        static constexpr struct {
            SIZE_T size;
            char   id[17];
        } variants[] {
            // Weighted depth and generic UV variants (Viewport b0).
            {5652, "\x35\x7b\xdd\x77\xc7\x36\xde\xdf\x84\xdc\x53\x5d\x6d\xeb\x04\x6a"},
            {8820, "\xd4\x8e\x72\x05\xc9\x76\xea\x6e\x86\xad\x50\x32\x13\x01\xc0\x26"},
            {8824, "\xe4\x0b\x70\x18\xef\x72\x6a\xb5\xf8\xd1\x90\x52\xcd\xe8\xa7\x74"},
            // Weighted generic wind, alternate dp4 projection (Viewport b1).
            {11524, "\x09\xe4\x16\x04\x17\x5c\x06\x48\xb1\xbb\x62\x4b\x8c\x7e\x7e\x75"},
            {10112, "\xc6\x09\xed\xee\xed\xef\xb5\x73\x19\x32\x90\xc0\x07\xd4\x5d\x38"},
            // Weighted cloth (Viewport b1, Skinning b3).
            {10252, "\xb6\x42\x7f\x88\xda\x69\x9a\x53\x20\x08\xa3\xf1\x8b\x8a\x55\x6a"},
            {10672, "\x95\x39\xdd\x33\x25\xf4\xf9\xeb\xec\x50\x08\x0d\x6f\xaf\xc6\x65"},
            // Wind-driven cloth without Skinning (Viewport b1, world b4).
            {9120, "\x33\xd2\x5c\xe8\x08\xab\xb5\x02\x91\x41\xde\x18\x2e\xe1\xa1\x08"},
            {9460, "\x65\xa9\xa8\x3a\x59\x75\xf7\x8e\xbc\x0a\x49\x0d\x11\x03\x64\xcf"},
        };
        for (const auto &variant : variants)
            if (size == variant.size && code.substr(4, 16) == std::string_view(variant.id, 16))
                return true;
        return false;
    }
} // namespace dxr_lab
