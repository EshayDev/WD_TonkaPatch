cmake_minimum_required(VERSION 3.28)
project(WD_Tower_Probe LANGUAGES CXX)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
set(patch_root "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(patch_build "${patch_root}/build/x64")
add_executable(tower_probe probe.cpp "${patch_root}/src/hooks/disconnect_hotkey_parser.cpp")
target_compile_features(tower_probe PRIVATE cxx_std_23)
target_compile_definitions(tower_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX SPDLOG_USE_STD_FORMAT)
target_compile_options(tower_probe PRIVATE /W4 /WX)
target_include_directories(tower_probe PRIVATE "${patch_root}/src"
    "${patch_build}/_deps/safetyhook-src/include"
    "${patch_build}/_deps/mini-src/src"
    "${patch_build}/_deps/spdlog-src/include")
