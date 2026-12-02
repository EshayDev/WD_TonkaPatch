include_guard(GLOBAL)

# NVIDIA DLSS SDK (NGX), pinned to a release tag and checked by hash. Only the
# headers, the static loader library and the DLSS runtime DLL are fetched; the
# whole repository is several hundred MB of samples and docs.
#
# The SDK is under NVIDIA's RTX SDK license (licenses/NVIDIA-DLSS-SDK.txt),
# not an open-source license, and must stay that way: it is downloaded at
# configure time rather than vendored into this repository.
set(DLSS_SDK_TAG "v310.9.16")
set(DLSS_SDK_URL "https://raw.githubusercontent.com/NVIDIA/DLSS/${DLSS_SDK_TAG}")
set(DLSS_SDK_DIR "${CMAKE_BINARY_DIR}/_deps/dlss-${DLSS_SDK_TAG}")

set(DLSS_SDK_FILES
    "LICENSE.txt|d4216e39ebef5f9b50a6712ebb37beeb5379862a67733a9999c651f21592aaf0"
    "include/nvsdk_ngx.h|dc38e7467cf415379c9d12ae1b6e4a494c453ed92720fb53e92aecb523e7b848"
    "include/nvsdk_ngx_defs.h|ea23f33497cd274860d1c25a97644fce807dcb0037c594547203343103fad03e"
    "include/nvsdk_ngx_helpers.h|5bcbadfe7478b802cf6d3aca4dc5ddd7d0889b99726e69c63f9e9bd555f44471"
    "include/nvsdk_ngx_params.h|943bc8cc5cdae03b6303016fbad3183636f2335ae27a2d18776798c3b4efabbc"
    "include/nvsdk_ngx_loader.h|abdf5f66a692620538357d29fdf78e3e2a677ee8140b7a638962ecb766585e75"
    "include/nvsdk_ngx_helpers_d3d.h|ec75224f36ed6580baaf250fa83620405ad81a1d98c2c436654a0c9cf6a6b8ba"
    "include/nvsdk_ngx_helpers_cuda.h|f2851a76107bdf4fbcb7b261f3c35573c312d8ecb4bc18fb02d9e2cec7705042"
    "lib/Windows_x86_64/x64/nvsdk_ngx_s.lib|7b9a5239c1145af5f645ab472aa066f9ea79db36ac819562312aae69d65f3765"
    "lib/Windows_x86_64/rel/nvngx_dlss.dll|d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e"
)

foreach(entry IN LISTS DLSS_SDK_FILES)
    string(REPLACE "|" ";" parts "${entry}")
    list(GET parts 0 rel_path)
    list(GET parts 1 sha256)
    set(dest "${DLSS_SDK_DIR}/${rel_path}")
    if(EXISTS "${dest}")
        file(SHA256 "${dest}" have)
        if(have STREQUAL sha256)
            continue()
        endif()
    endif()
    message(STATUS "DLSS SDK: downloading ${rel_path}")
    file(DOWNLOAD "${DLSS_SDK_URL}/${rel_path}" "${dest}"
        EXPECTED_HASH SHA256=${sha256}
        TLS_VERIFY ON
        STATUS dl_status
    )
    list(GET dl_status 0 dl_code)
    if(NOT dl_code EQUAL 0)
        list(GET dl_status 1 dl_msg)
        message(FATAL_ERROR "DLSS SDK: failed to download ${rel_path}: ${dl_msg}")
    endif()
endforeach()

# nvsdk_ngx_s.lib is built against the static release CRT, which matches the
# project's /MT. Debug builds link it too; NGX only exposes a C ABI.
add_library(NGX::SDK STATIC IMPORTED GLOBAL)
set_target_properties(NGX::SDK PROPERTIES
    IMPORTED_LOCATION "${DLSS_SDK_DIR}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${DLSS_SDK_DIR}/include"
    INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${DLSS_SDK_DIR}/include"
)
target_link_libraries(NGX::SDK INTERFACE d3d11 dxgi)

set(DLSS_RUNTIME_DLL "${DLSS_SDK_DIR}/lib/Windows_x86_64/rel/nvngx_dlss.dll" CACHE INTERNAL "")
set(DLSS_SDK_LICENSE "${DLSS_SDK_DIR}/LICENSE.txt" CACHE INTERNAL "")
