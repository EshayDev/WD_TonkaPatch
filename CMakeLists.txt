cmake_minimum_required(VERSION 3.28)

# spdlog's cmake_minimum_required(VERSION 3.10) is the binding constraint
set(CMAKE_POLICY_VERSION_MINIMUM 3.10)

project(WD_TonkaPatch
    LANGUAGES CXX RC
    VERSION 0.5.2
)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "WD_TonkaPatch is x64 only")
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

option(TONKAPATCH_WERROR "Treat warnings as errors" OFF)

include(cmake/deps/safetyhook.cmake)
include(cmake/deps/Hooking.Patterns.cmake)
include(cmake/deps/mINI.cmake)
include(cmake/deps/spdlog.cmake)
include(cmake/deps/dlss.cmake)
include(cmake/deps/streamline.cmake)
include(cmake/deps/fidelityfx.cmake)
include(cmake/deps/antilag.cmake)

# ---- Generated version info -------------------------------------------------

set(GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
configure_file(src/resources/plugin_info.hpp.in "${GENERATED_DIR}/plugin_info.hpp" @ONLY)
set(PLUGIN_NAME "${PROJECT_NAME}")
configure_file(src/resources/version.rc.in "${GENERATED_DIR}/${PLUGIN_NAME}.rc" @ONLY)

# ---- Plugin -----------------------------------------------------------------

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/*.cpp")
add_library(${PROJECT_NAME} SHARED ${SOURCES} "${GENERATED_DIR}/${PROJECT_NAME}.rc")
include(cmake/deps/xess.cmake)

function(configure_plugin target)
    set_target_properties(${target} PROPERTIES
        CXX_STANDARD 23
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        PREFIX ""
        SUFFIX ".asi"
    )

    target_include_directories(${target} PRIVATE src "${GENERATED_DIR}")

    target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)

    # clang-cl reads "-Wall" as "-Weverything", so warnings use the MSVC spelling.
    target_compile_options(${target} PRIVATE
        /W4
        /wd4201
        /GS
        $<$<BOOL:${TONKAPATCH_WERROR}>:/WX>
        # Release builds keep a PDB so crash dumps and stack traces are readable.
        $<$<CONFIG:Release>:/Z7>
    )

    target_link_options(${target} PRIVATE
        /DYNAMICBASE
        /NXCOMPAT
        # Skip CRT static teardown on process exit (see dll_entry.cpp).
        /ENTRY:patch_dll_entry
        $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF>
    )

    target_precompile_headers(${target} PRIVATE
        <Windows.h>
        <mini/ini.h>
        <spdlog/spdlog.h>
    )
endfunction()

configure_plugin(${PROJECT_NAME})
option(WD_DXR_LAB "Build the local native DLSS shadow diagnostic" OFF)
if(WD_DXR_LAB)
    find_program(DXR_DXC dxc REQUIRED)
    set(DXR_SHADER "${GENERATED_DIR}/dxr_shader.h")
    set(DXR_FILTER "${GENERATED_DIR}/dxr_filter.h")
    add_custom_command(OUTPUT "${DXR_FILTER}"
        COMMAND "${DXR_DXC}" -T cs_6_5 -E filterSun -Vn dxr_filter -Fh "${DXR_FILTER}"
                "${CMAKE_SOURCE_DIR}/src/hooks/dxr.hlsl"
        DEPENDS src/hooks/dxr.hlsl VERBATIM)
    add_custom_command(OUTPUT "${DXR_SHADER}"
        COMMAND "${DXR_DXC}" -T cs_6_5 -E main -Vn dxr_shader -Fh "${DXR_SHADER}"
                "${CMAKE_SOURCE_DIR}/src/hooks/dxr.hlsl"
        DEPENDS src/hooks/dxr.hlsl VERBATIM)
    get_filename_component(DXR_SDK_BIN "${DXR_DXC}" DIRECTORY)
    find_program(DXR_FXC fxc HINTS "${DXR_SDK_BIN}" REQUIRED)
    set(DXR_VIEW "${GENERATED_DIR}/dxr_view.h")
    add_custom_command(OUTPUT "${DXR_VIEW}"
        COMMAND "${DXR_FXC}" /nologo /T cs_5_0 /E main /Vn dxr_view /Fh "${DXR_VIEW}"
                "${CMAKE_SOURCE_DIR}/src/hooks/dxr_view.hlsl"
        DEPENDS src/hooks/dxr_view.hlsl VERBATIM)
    set(DXR_PACK "${GENERATED_DIR}/dxr_pack.h")
    set(DXR_DEDUP "${GENERATED_DIR}/dxr_dedup.h")
    add_custom_command(OUTPUT "${DXR_DEDUP}"
        COMMAND "${DXR_FXC}" /nologo /T cs_5_0 /E packUnique /Vn dxr_dedup /Fh "${DXR_DEDUP}"
                "${CMAKE_SOURCE_DIR}/src/hooks/dxr_view.hlsl"
        DEPENDS src/hooks/dxr_view.hlsl VERBATIM)
    set(DXR_VEHICLE "${GENERATED_DIR}/dxr_vehicle.h")
    add_custom_command(OUTPUT "${DXR_PACK}"
        COMMAND "${DXR_FXC}" /nologo /T cs_5_0 /E packVehicles /Vn dxr_pack /Fh "${DXR_PACK}"
                "${CMAKE_SOURCE_DIR}/src/hooks/dxr_view.hlsl"
        DEPENDS src/hooks/dxr_view.hlsl VERBATIM)
    add_custom_command(OUTPUT "${DXR_VEHICLE}"
        COMMAND "${DXR_DXC}" -T cs_6_5 -E buildVehicles -Vn dxr_vehicle -Fh "${DXR_VEHICLE}"
                "${CMAKE_SOURCE_DIR}/src/hooks/dxr.hlsl"
        DEPENDS src/hooks/dxr.hlsl VERBATIM)
    target_sources(${PROJECT_NAME} PRIVATE "${DXR_SHADER}" "${DXR_FILTER}" "${DXR_VIEW}"
                   "${DXR_PACK}" "${DXR_VEHICLE}" "${DXR_DEDUP}")
    foreach(ALPHA 0 1)
        set(CASTER_VS "${GENERATED_DIR}/dxr_rigid${ALPHA}.h")
        add_custom_command(OUTPUT "${CASTER_VS}"
            COMMAND "${DXR_FXC}" /nologo /T vs_5_0 /E main /D ALPHA=${ALPHA}
                    /Vn dxr_rigid${ALPHA} /Fh "${CASTER_VS}" "${CMAKE_SOURCE_DIR}/src/hooks/dxr_rigid.hlsl"
            DEPENDS src/hooks/dxr_rigid.hlsl VERBATIM)
        target_sources(${PROJECT_NAME} PRIVATE "${CASTER_VS}")
    endforeach()
    target_link_libraries(${PROJECT_NAME} PRIVATE d3dcompiler)
    target_compile_definitions(${PROJECT_NAME} PRIVATE WD_DXR_LAB)
endif()
target_link_libraries(${PROJECT_NAME} PRIVATE
    safetyhook
    HookingPatterns
    mINI
    spdlog::spdlog_header_only
    NGX::SDK
    Streamline::Headers
    FidelityFX::Headers
    AntiLag2::Headers
    dxgi
    winmm
    ole32
    cabinet
    gdi32
    ws2_32
)

# ---- Ship the INIs and graphics runtimes beside the ASI -----------------------

# The DLAA hook points NGX at the ASI's own directory to find nvngx_dlss.dll.

add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/${PROJECT_NAME}.ini"
        "$<TARGET_FILE_DIR:${PROJECT_NAME}>/${PROJECT_NAME}.ini"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/${PROJECT_NAME}_DEBUG.ini"
        "$<TARGET_FILE_DIR:${PROJECT_NAME}>/${PROJECT_NAME}_DEBUG.ini"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${DLSS_RUNTIME_DLL}"
        "$<TARGET_FILE_DIR:${PROJECT_NAME}>/nvngx_dlss.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${FFX_RUNTIME_DLL}"
        "$<TARGET_FILE_DIR:${PROJECT_NAME}>/amd_fidelityfx_dx12.dll"
)
