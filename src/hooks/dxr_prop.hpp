#pragma once

#include <d3d11.h>
#include <string_view>

namespace dxr_lab {
    // Rigid atlas VS: cb2 mesh decompression, cb1 per-object world matrix,
    // cb0 facetted projection. Only position and clip distances leave the VS.
    // Require a single instance and no pixel shader at draw time as well.
    inline bool propCaster(const void *bytes, SIZE_T size) {
        if (!bytes || (size != 4632 && size != 4600))
            return false;
        const std::string_view code(static_cast<const char *>(bytes), size);
        if (!code.starts_with("DXBC"))
            return false;
        const auto id = code.substr(4, 16);
        return (size == 4632 && id == "\xa7\x07\x3c\x7c\xdc\x40\x67\xaa\x6c\x6d\xdb\x97\x75\x20\x20\xe9") ||
               (size == 4600 && id == "\x79\xe6\x77\xe9\xfa\x8f\x71\xb4\x7c\x38\x4f\x64\x76\x34\xb0\x1f");
    }
}
