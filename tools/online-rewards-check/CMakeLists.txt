cmake_minimum_required(VERSION 3.28)
project(online_rewards_check LANGUAGES CXX)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
set(patch_root "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(patch_build "${patch_root}/build/x64")
add_executable(online-rewards-check main.cpp
    "${patch_root}/src/logger.cpp"
    "${patch_root}/src/mem/hook.cpp"
    "${patch_root}/src/mem/protect.cpp")
target_compile_features(online-rewards-check PRIVATE cxx_std_23)
target_compile_definitions(online-rewards-check PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX SPDLOG_USE_STD_FORMAT)
target_compile_options(online-rewards-check PRIVATE /W4 /WX)
target_include_directories(online-rewards-check PRIVATE
    "${patch_root}/src"
    "${patch_build}/_deps/safetyhook-src/include"
    "${patch_build}/_deps/mini-src/src"
    "${patch_build}/_deps/spdlog-src/include")
target_link_libraries(online-rewards-check PRIVATE
    "${patch_build}/lib/Release/safetyhook.lib"
    "${patch_build}/lib/Release/Zydis.lib"
    "${patch_build}/lib/Release/Zycore.lib")
