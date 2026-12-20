include_guard(GLOBAL)

# Intel XeSS SDK v3.0.2. Only the cross-vendor D3D12 path is used.
set(XESS_REV "8fe81bdbbaf00b3c1b733fd0d830c333dc84e6f0")
set(XESS_DIR "${CMAKE_BINARY_DIR}/_deps/xess-3.0.2")
set(XESS_FILES
    "bin/libxell.dll|d2030dcd694fda8f2ec7e044b13e6db8f0b56d4ba9113a5efad334e3f3ded8c7"
    "bin/libxess.dll|251659dd84a3e84de67c886a4186e01f3eca49b00641906fe38bb6b807e5d5b7"
    "bin/libxess_fg.dll|ec5e0c65e075570c6ede72618bb666d0be0c2e10b2ea9762c0fe8cb8e375ab27"
    "inc/xell/xell.h|0a65a677001edf473156e6ed1d6cf97150fa12ff9930811bbaf4613b080c11b2"
    "inc/xell/xell_d3d12.h|e3b07f2f3adc317416a6aaa2343ae9b56c7707a34bb0e56fbefea14463a76bce"
    "inc/xess/xess.h|98dc435f5aed252d83a161fc1f86223f20c67eb863214fe3b5cb215a3f6e3319"
    "inc/xess/xess_d3d12.h|a582a60c3e39ee6fd6aa4871e23082cfb5ec510f98a19fc04acf7a7edb2f6b6c"
    "inc/xess_fg/xefg_swapchain.h|39f20fc1eef0b5d3fd41e25a2c5c04734d1a2cbdcf3f3da1c86cefef181ce976"
    "inc/xess_fg/xefg_swapchain_d3d12.h|1aa9a1c31214aaefb2c4ca4fd3bce29a166c8384148466d69f679ea554cf2dbc"
)
foreach(entry IN LISTS XESS_FILES)
    string(REPLACE "|" ";" parts "${entry}")
    list(GET parts 0 rel_path)
    list(GET parts 1 sha256)
    set(dest "${XESS_DIR}/${rel_path}")
    if(EXISTS "${dest}")
        file(SHA256 "${dest}" have)
        if(have STREQUAL sha256)
            continue()
        endif()
    endif()
    # Use Windows curl's system trust store, and verify before replacing the cached file.
    message(STATUS "Intel XeSS SDK: downloading ${rel_path}")
    execute_process(
        COMMAND curl.exe --fail --silent --show-error --location --retry 2 --create-dirs
            --output "${dest}.tmp"
            "https://raw.githubusercontent.com/intel/xess/${XESS_REV}/${rel_path}"
        COMMAND_ERROR_IS_FATAL ANY
    )
    file(SHA256 "${dest}.tmp" have)
    if(NOT have STREQUAL sha256)
        message(FATAL_ERROR "Intel XeSS SDK v3.0.2: unexpected SHA256 for ${rel_path}")
    endif()
    file(RENAME "${dest}.tmp" "${dest}")
endforeach()

target_include_directories(${PROJECT_NAME} SYSTEM PRIVATE
    "${XESS_DIR}/inc"
    "${XESS_DIR}/inc/xess_fg"
    "${XESS_DIR}/inc/xell"
)
add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${XESS_DIR}/bin/libxess.dll"
        "${XESS_DIR}/bin/libxess_fg.dll"
        "${XESS_DIR}/bin/libxell.dll"
        "$<TARGET_FILE_DIR:${PROJECT_NAME}>"
    VERBATIM
)
