#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstring>
#include "logger.hpp"

namespace dxr_lab {
    inline constexpr GUID contactId {
        0xe6d8cd83, 0x5686, 0x4ad2, {0xbd, 0xa7, 0xd1, 0x3c, 0x64, 0x66, 0x28, 0x92}};

    inline Microsoft::WRL::ComPtr<ID3DBlob> withoutContacts(const void *bytes, SIZE_T size) {
        // TFoWC2: the last IF_NZ guards 16 camera-depth taps and a multiply
        // of the already computed sun visibility. Keep the earlier PCF branch,
        // probe RGB, depth, and both shadow map inputs exactly as shipped.
        struct Variant { UINT size, branch; std::uint64_t fingerprint; UINT checksum[4]; };
        constexpr Variant known[] {
            {32868, 17572, 0xf96385db6f9b2b07ull, {0xe8f4522f, 0x6215f70c, 0x89c8e280, 0x8cc8b428}},
            {41080, 25784, 0x1bdfb4b7cab4f1c4ull, {0x6bb34eb4, 0xa50bdf5e, 0x4f7ec354, 0xe167eaed}},
            {40020, 24724, 0x46e5c83cae8c8e62ull, {0xcd379ee4, 0x40eadb68, 0x494497a3, 0x20e1bcfe}},
        };
        for (const auto &v : known) {
            if (!bytes || size != v.size)
                continue;
            const auto *src = static_cast<const unsigned char *>(bytes);
            std::uint64_t hash = 14695981039346656037ull;
            for (SIZE_T i = 0; i < size; ++i)
                hash = (hash ^ src[i]) * 1099511628211ull;
            constexpr UINT condition[] {0x0304001f, 0x0010000a, 0}; // if_nz r0.x
            if (hash != v.fingerprint || std::memcmp(src + v.branch, condition, sizeof(condition)))
                return {};
            Microsoft::WRL::ComPtr<ID3DBlob> copy;
            if (FAILED(D3DCreateBlob(size, &copy)))
                return {};
            auto *data = static_cast<unsigned char *>(copy->GetBufferPointer());
            std::memcpy(data, bytes, size);
            constexpr UINT literal = 0x00004001; // scalar immediate; index word is already zero
            std::memcpy(data + v.branch + 4, &literal, sizeof(literal));
            // Precomputed DXBC container checksum for this exact edited variant.
            std::memcpy(data + 4, v.checksum, sizeof(v.checksum));
            return copy;
        }
        return {};
    }

    inline void tagContact(const void *bytes, SIZE_T size, ID3D11ClassLinkage *link, void **out) {
        if (!out || !*out || link)
            return;
        auto code = withoutContacts(bytes, size);
        if (!code)
            return;
        auto *original = static_cast<ID3D11PixelShader *>(*out);
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        Microsoft::WRL::ComPtr<ID3D11PixelShader> alternate;
        original->GetDevice(&device);
        // The alternate cannot match the fingerprint on re-entry.
        HRESULT hr = device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(),
                                               nullptr, &alternate);
        if (SUCCEEDED(hr) && alternate.Get() != original)
            hr = original->SetPrivateDataInterface(contactId, alternate.Get());
        log::get()->info("DXR lab: TFoWC2 contact variant {} bytes ready={} hr={:#x}",
                         size, SUCCEEDED(hr) && alternate.Get() != original, UINT(hr));
    }
}
