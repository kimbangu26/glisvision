cmake_minimum_required(VERSION 3.24)
project(zu_regie LANGUAGES C CXX)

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

# ---------------------------------------------------------------- libsrt (sans chiffrement en v0.1)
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

# ---------------------------------------------------------------- Zu Régie (application fenêtrée)
add_executable(zu_regie WIN32
    src/win/ui.cpp
    src/win/audio_out.cpp
    src/win/media.cpp
    src/win/qr.cpp
    src/win/live.cpp
    src/win/mixer.cpp
    src/win/main.cpp
    src/win/gpu.cpp
    src/win/guids.cpp
    src/win/mf_decoder.cpp
    src/win/compositor.cpp
    src/win/mf_encoder.cpp
    src/win/sources.cpp
    src/win/replay.cpp
    src/win/remote.cpp
    src/win/intercom.cpp
    src/win/output.cpp)
target_compile_definitions(zu_regie PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(zu_regie PRIVATE
    ${srt_SOURCE_DIR}/srtcore ${srt_SOURCE_DIR}/common ${srt_BINARY_DIR})
target_link_libraries(zu_regie PRIVATE zu_s3_common srt_static
    d3d11 dxgi d2d1 dwrite windowscodecs comdlg32 mfplat mf mfreadwrite ole32 oleaut32 shell32 winmm ws2_32 iphlpapi secur32 crypt32 ncrypt)
if(NOT MSVC)
    # MinGW / Zig : les GUID viennent de src/win/guids.cpp ; libc++ et runtime liés statiquement.
    target_link_libraries(zu_regie PRIVATE uuid)
    target_link_options(zu_regie PRIVATE -static)
    target_link_options(zu_regie PRIVATE -Wl,--subsystem,windows)   # pas de fenêtre console
endif()
if(MSVC)
    target_compile_options(zu_regie PRIVATE /W4 /utf-8 /permissive-)
    target_compile_options(zu_s3_common PRIVATE /utf-8)
    target_compile_options(zu_s3_tests PRIVATE /utf-8)
    target_link_libraries(zu_regie PRIVATE mfuuid strmiids wmcodecdspuuid)
    target_link_options(zu_regie PRIVATE /ENTRY:mainCRTStartup)
endif()

# Outil d'essai (non installé) : faux téléphone Zu Camera pour l'intercom des cadreurs.
add_executable(zu_fake_cam_intercom EXCLUDE_FROM_ALL tests/fake_cam_intercom.cpp)
target_include_directories(zu_fake_cam_intercom PRIVATE ${srt_SOURCE_DIR}/srtcore ${srt_SOURCE_DIR}/common ${srt_BINARY_DIR})
target_link_libraries(zu_fake_cam_intercom PRIVATE srt_static ws2_32)
if(NOT MSVC)
    target_link_options(zu_fake_cam_intercom PRIVATE -static)
endif()
