#pragma once

#include <algorithm>
#include <array>
#include <d3d11.h>
#include <string_view>

namespace hooks::anisotropic_filtering {
    // Material samplers from the stock engine/shaders/SamplerStates.xml.
    // Match names, not descriptor shapes: Video deliberately uses manual UV
    // wrapping; lookup, depth, noise and no-mip samplers must keep their filters.
    inline constexpr auto material_samplers =
        std::to_array<std::string_view>({"GenericMaskWrap",
                                         "AAAColorWrap",
                                         "AAANormalWrap",
                                         "SkinClothColorWrap",
                                         "SkinClothNormalWrap",
                                         "WeaponColorWrap",
                                         "VehicleColorWrap",
                                         "VehicleNormalWrap",
                                         "LeafWrap",
                                         "LeafClamp",
                                         "BigLeafColorWrap",
                                         "ColorMirror",
                                         "ColorClamp",
                                         "ProjectedTextureWithMipLodBias",
                                         "ColorBlackTransparentBorder",
                                         "ColorWhiteTransparentBorder",
                                         "ColorWhiteOpaqueBorder",
                                         "ColorWrap",
                                         "NormalClamp",
                                         "NormalWrap",
                                         "NormalWrapAniso",
                                         "RaindropSplashes",
                                         "WaterNormal",
                                         "RainNormal",
                                         "TerrainColorClamp",
                                         "TerrainColorWrap",
                                         "TerrainNormalWrap",
                                         "ColorWrapAniso",
                                         "ColorClampAniso",
                                         "RoadColorWrap",
                                         "RoadNormalWrap"});

    inline auto is_material_sampler(std::string_view name) -> bool {
        return std::ranges::find(material_samplers, name) != material_samplers.end();
    }

    inline auto is_ordinary_filter(D3D11_FILTER filter) -> bool {
        // Only ordinary filtering. Preserve comparison/minimum/maximum modes
        // even if another mod adds one to a material sampler definition.
        return (static_cast<unsigned>(filter) & 0x180U) == 0;
    }

    inline auto upgrade(D3D11_SAMPLER_DESC &desc) -> bool {
        if (!is_ordinary_filter(desc.Filter)) {
            return false;
        }
        const bool changed = desc.Filter != D3D11_FILTER_ANISOTROPIC || desc.MaxAnisotropy != 16;
        desc.Filter        = D3D11_FILTER_ANISOTROPIC;
        desc.MaxAnisotropy = 16;
        return changed;
    }
} // namespace hooks::anisotropic_filtering
