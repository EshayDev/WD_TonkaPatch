include_guard(GLOBAL)

# FSR 3 upscaling and frame generation share AMD's signed DX12 DLL.
# Fetch only those files, not the samples, shader toolchain or Vulkan backend.
set(FFX_TAG "v1.1.4")
set(FFX_URL "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/${FFX_TAG}")
set(FFX_DIR "${CMAKE_BINARY_DIR}/_deps/fidelityfx-${FFX_TAG}")
set(FFX_FILES
    "ffx-api/include/ffx_api/ffx_upscale.h|1155bcdcea9c10e6a95507bc9422ca062a853ac84250f0b09a637a66836b3ac1"
    "ffx-api/include/ffx_api/ffx_api.h|408b4203545e8299ed188fbb1d9ddfe0932b73ea6e8b14fe10edcf1f45771561"
    "ffx-api/include/ffx_api/ffx_api_loader.h|7be51b7bf1e640b84c0c7f22a9db50a6816debce3755b51224e56c89501659c3"
    "ffx-api/include/ffx_api/ffx_api_types.h|dee2782813d22047c068e0fb27d1347324f8ce79d280a4672848b3b294cb12fe"
    "ffx-api/include/ffx_api/ffx_framegeneration.h|344936dccf49267d4421d1d74dc6db617d0a83c5a9f5991841325e812a38f127"
    "ffx-api/include/ffx_api/dx12/ffx_api_dx12.h|215804fba316acb81d2c463b6bbce36c53cc63465c15b8c9858554c8111fae24"
    "PrebuiltSignedDLL/amd_fidelityfx_dx12.dll|12a5081257ec95b0b53ad51b4a87fb3c03f97fe0bbb59f9496968f8d50ef93a6"
)

foreach(entry IN LISTS FFX_FILES)
    string(REPLACE "|" ";" parts "${entry}")
    list(GET parts 0 rel_path)
    list(GET parts 1 sha256)
    set(dest "${FFX_DIR}/${rel_path}")
    if(EXISTS "${dest}")
        file(SHA256 "${dest}" have)
        if(have STREQUAL sha256)
            continue()
        endif()
    endif()
    message(STATUS "FidelityFX SDK: downloading ${rel_path}")
    file(DOWNLOAD "${FFX_URL}/${rel_path}" "${dest}"
        EXPECTED_HASH SHA256=${sha256}
        TLS_VERIFY ON
    )
endforeach()

add_library(FidelityFX::Headers INTERFACE IMPORTED GLOBAL)
target_include_directories(FidelityFX::Headers SYSTEM INTERFACE
    "${FFX_DIR}/ffx-api/include"
    "${FFX_DIR}/ffx-api/include/ffx_api"
)
set(FFX_RUNTIME_DLL "${FFX_DIR}/PrebuiltSignedDLL/amd_fidelityfx_dx12.dll")
