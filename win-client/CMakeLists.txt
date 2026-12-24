cmake_minimum_required(VERSION 3.20)
project(win_mirror_client LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    # Link static C++ runtime so WinMirrorClient.exe runs on any Windows 10/11 PC with zero DLL dependencies.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

add_executable(WinMirrorClient WIN32
    src/main.cpp
    src/saved_hosts.cpp
    src/host_discovery.cpp
    src/wasapi_player.cpp
    src/video_pipeline.cpp
    src/stream_client.cpp
)

target_include_directories(WinMirrorClient PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(WinMirrorClient PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

if(MSVC)
    target_compile_options(WinMirrorClient PRIVATE /W4 /EHsc /utf-8)
else()
    target_compile_options(WinMirrorClient PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
    target_link_options(WinMirrorClient PRIVATE -static -mwindows)
endif()

target_link_libraries(WinMirrorClient PRIVATE
    d3d11
    dxgi
    mfplat
    mfuuid
    ws2_32
    winmm
    ole32
    uuid
    comctl32
    imm32
    shell32
    user32
    gdi32
)
