cmake_minimum_required(VERSION 3.28)

# spdlog's cmake_minimum_required(VERSION 3.10) is the binding constraint
set(CMAKE_POLICY_VERSION_MINIMUM 3.10)

project(WD_TonkaPatch
    LANGUAGES CXX RC
    VERSION 0.3.4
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

# ---- Generated version info -------------------------------------------------

set(GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
configure_file(src/resources/plugin_info.hpp.in "${GENERATED_DIR}/plugin_info.hpp" @ONLY)
set(ADDON_NAME "${PROJECT_NAME}_GameData")
foreach(PLUGIN_NAME IN ITEMS ${PROJECT_NAME} ${ADDON_NAME})
    configure_file(src/resources/version.rc.in "${GENERATED_DIR}/${PLUGIN_NAME}.rc" @ONLY)
endforeach()
configure_file(src/resources/data.rc.in "${GENERATED_DIR}/data.rc" @ONLY)

# ---- Plugin -----------------------------------------------------------------

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/*.cpp")
file(GLOB GAMEDATA_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/gamedata/*.cpp")
list(FILTER SOURCES EXCLUDE REGEX "/(addon/|gamedata/|early/game_data[.]cpp$|hooks/tower_fast_travel[.]cpp$)")
add_library(${PROJECT_NAME} SHARED ${SOURCES} "${GENERATED_DIR}/${PROJECT_NAME}.rc")
add_library(${ADDON_NAME} SHARED ${GAMEDATA_SOURCES}
    src/addon/main.cpp src/early/game_data.cpp src/hooks/tower_fast_travel.cpp
    src/dll_entry.cpp src/logger.cpp src/win32/pe.cpp src/config/file_watcher.cpp
    src/hooks/disconnect_hotkey_parser.cpp "${GENERATED_DIR}/${ADDON_NAME}.rc" "${GENERATED_DIR}/data.rc")
# The embedded specs are compiled into data.rc; rebuild it when they change.
set_property(SOURCE "${GENERATED_DIR}/data.rc" APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_SOURCE_DIR}/data/tower_fast_travel.json"
    "${CMAKE_SOURCE_DIR}/data/world_tuning.json")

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
configure_plugin(${ADDON_NAME})
target_link_libraries(${PROJECT_NAME} PRIVATE
    safetyhook
    HookingPatterns
    mINI
    spdlog::spdlog_header_only
    NGX::SDK
    Streamline::Headers
    dxgi
    winmm
    ole32
    cabinet
    gdi32
    ws2_32
)
target_link_libraries(${ADDON_NAME} PRIVATE safetyhook mINI spdlog::spdlog_header_only cabinet)

# ---- Ship the INI and the DLSS runtime beside the ASI -------------------------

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
)

add_custom_command(TARGET ${ADDON_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/${ADDON_NAME}.ini"
        "${CMAKE_SOURCE_DIR}/${ADDON_NAME}_DEBUG.ini"
        "$<TARGET_FILE_DIR:${ADDON_NAME}>"
)

# ---- Dev check: the game-data edits without the game -------------------------

option(TONKAPATCH_DATA_CHECK "Build the data-check dev tool" OFF)
if(TONKAPATCH_DATA_CHECK)
    add_executable(data-check tools/data-check/main.cpp ${GAMEDATA_SOURCES})
    set_target_properties(data-check PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)
    target_include_directories(data-check PRIVATE src)
    target_compile_definitions(data-check PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX
        TONKAPATCH_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    target_link_libraries(data-check PRIVATE cabinet)
endif()
