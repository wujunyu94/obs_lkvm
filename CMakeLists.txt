cmake_minimum_required(VERSION 3.24)
project(obs_lkvm VERSION 1.0.2 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Read-only SDK root (OBS Studio 33.0.3, Qt6, nlohmann/json.hpp).
# Pass via -DOBS_LKVM_THIRD_PARTY_DIR=<path> or environment variable OBS_LKVM_THIRD_PARTY_DIR.
set(OBS_LKVM_THIRD_PARTY_DIR "" CACHE PATH "Read-only third-party SDK root")
if(NOT OBS_LKVM_THIRD_PARTY_DIR AND DEFINED ENV{OBS_LKVM_THIRD_PARTY_DIR})
    file(TO_CMAKE_PATH "$ENV{OBS_LKVM_THIRD_PARTY_DIR}" OBS_LKVM_THIRD_PARTY_DIR)
endif()
if(NOT OBS_LKVM_THIRD_PARTY_DIR)
    message(FATAL_ERROR "Set -DOBS_LKVM_THIRD_PARTY_DIR=<path> (or env OBS_LKVM_THIRD_PARTY_DIR) pointing to the SDK directory containing obs-sdk-33.0.3, qt6, and nlohmann/json.hpp.")
endif()

set(OBS_SDK_DIR "${OBS_LKVM_THIRD_PARTY_DIR}/obs-sdk-33.0.3" CACHE PATH "OBS Studio 33.0.3 SDK root")
set(QT6_DIR "${OBS_LKVM_THIRD_PARTY_DIR}/qt6" CACHE PATH "Qt6 SDK root")

if(MSVC)
    # x64 SSE2 baseline ONLY (NO /arch:AVX2) for maximum compatibility with older CPUs.
    # /Brepro ensures deterministic builds; /d1trimfile strips local workspace/build/SDK paths.
    add_compile_options(
        /utf-8 /W4 /permissive- /Zc:__cplusplus /guard:cf /sdl /Brepro
        "/d1trimfile:${CMAKE_SOURCE_DIR}"
        "/d1trimfile:${CMAKE_BINARY_DIR}"
        "/d1trimfile:${OBS_LKVM_THIRD_PARTY_DIR}"
    )
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
endif()

add_subdirectory(core)
add_subdirectory(obs_plugin)
add_subdirectory(tests)
