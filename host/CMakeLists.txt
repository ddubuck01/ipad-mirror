cmake_minimum_required(VERSION 3.20)
project(ipad_mirror_host LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    # Link static C++ runtime so ipad_mirror_host.exe runs on any office/home Windows PC without VC++ Redistributable.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

add_executable(ipad_mirror_host
    src/main.cpp
    src/dxgi_capture.cpp
    src/nvenc_encoder.cpp
    src/mf_encoder.cpp
    src/stream_server.cpp
    src/usbmux_client.cpp
    src/input_injector.cpp
    src/wasapi_audio.cpp
)

target_include_directories(ipad_mirror_host PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvenc
)

target_compile_definitions(ipad_mirror_host PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

if(MSVC)
    target_compile_options(ipad_mirror_host PRIVATE /W4 /EHsc /utf-8)
else()
    target_compile_options(ipad_mirror_host PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
    target_link_options(ipad_mirror_host PRIVATE -static)
endif()

target_link_libraries(ipad_mirror_host PRIVATE
    d3d11
    dxgi
    mfplat
    mfuuid
    strmiids
    ws2_32
    winmm
    iphlpapi
    ole32
    uuid
    gdi32
    user32
)
