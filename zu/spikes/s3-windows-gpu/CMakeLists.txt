cmake_minimum_required(VERSION 3.24)
project(zu_s3_windows_gpu LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ---------------------------------------------------------------- code portable + tests (Windows et Linux)
add_library(zu_s3_common STATIC src/common/ts.cpp src/common/h264.cpp)
target_include_directories(zu_s3_common PUBLIC src/common)

add_executable(zu_s3_tests tests/test_portable.cpp)
target_link_libraries(zu_s3_tests PRIVATE zu_s3_common)
enable_testing()
add_test(NAME portable COMMAND zu_s3_tests ${CMAKE_CURRENT_BINARY_DIR})

if(NOT WIN32)
    message(STATUS "Hors Windows : seuls le code portable et ses tests sont construits.")
    return()
endif()

# ---------------------------------------------------------------- libsrt (sans chiffrement pour le spike)
include(FetchContent)
set(ENABLE_ENCRYPTION OFF CACHE BOOL "" FORCE)
set(ENABLE_APPS OFF CACHE BOOL "" FORCE)
set(ENABLE_SHARED OFF CACHE BOOL "" FORCE)
set(ENABLE_STATIC ON CACHE BOOL "" FORCE)
set(ENABLE_STDCXX_SYNC ON CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(ENABLE_UNITTESTS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(srt
    URL https://github.com/Haivision/srt/archive/refs/tags/v1.5.4.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(srt)

# ---------------------------------------------------------------- régie GPU
add_executable(zu_s3
    src/win/main.cpp
    src/win/gpu.cpp
    src/win/guids.cpp
    src/win/mf_decoder.cpp
    src/win/compositor.cpp
    src/win/mf_encoder.cpp
    src/win/sources.cpp)
target_compile_definitions(zu_s3 PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(zu_s3 PRIVATE
    ${srt_SOURCE_DIR}/srtcore ${srt_SOURCE_DIR}/common ${srt_BINARY_DIR})
target_link_libraries(zu_s3 PRIVATE zu_s3_common srt_static
    d3d11 dxgi mfplat mf ole32 oleaut32 winmm ws2_32)
if(NOT MSVC)
    # MinGW / Zig : les GUID viennent de src/win/guids.cpp ; libc++ et runtime liés statiquement.
    target_link_libraries(zu_s3 PRIVATE uuid)
    target_link_options(zu_s3 PRIVATE -static)
endif()
if(MSVC)
    target_compile_options(zu_s3 PRIVATE /W4 /utf-8 /permissive-)
    target_compile_options(zu_s3_common PRIVATE /utf-8)
    target_compile_options(zu_s3_tests PRIVATE /utf-8)
    target_link_libraries(zu_s3 PRIVATE mfuuid strmiids wmcodecdspuuid)
endif()
