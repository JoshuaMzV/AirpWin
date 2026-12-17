cmake_minimum_required(VERSION 3.24)
project(AirpWin VERSION 0.8.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "AirpWin targets Windows.")
endif()

find_package(OpenSSL REQUIRED)
find_path(LIBPLIST_INCLUDE_DIR plist/plist.h REQUIRED)
find_library(LIBPLIST_LIBRARY NAMES plist-2.0 plist REQUIRED)

set(FFMPEG_ROOT "D:/Dev/ffmpeg" CACHE PATH "Path to prebuilt FFmpeg win64 shared SDK")
set(FFMPEG_INCLUDE_DIR "${FFMPEG_ROOT}/include")
find_library(AVCODEC_LIB NAMES avcodec HINTS "${FFMPEG_ROOT}/lib" REQUIRED)
find_library(AVUTIL_LIB  NAMES avutil  HINTS "${FFMPEG_ROOT}/lib" REQUIRED)
find_library(SWSCALE_LIB    NAMES swscale    HINTS "${FFMPEG_ROOT}/lib" REQUIRED)
find_library(SWRESAMPLE_LIB NAMES swresample HINTS "${FFMPEG_ROOT}/lib" REQUIRED)

add_library(playfair STATIC
    third_party/playfair/playfair.c
    third_party/playfair/sap_hash.c
    third_party/playfair/omg_hax.c
    third_party/playfair/modified_md5.c
    third_party/playfair/hand_garble.c
)
target_include_directories(playfair PUBLIC third_party/playfair)
if(MSVC)
    target_compile_options(playfair PRIVATE /W0)
endif()

add_executable(AirpWin WIN32
    src/main.cpp
    src/app.rc
    src/core/logger.cpp
    src/core/session_manager.cpp
    src/core/updater.cpp
    src/net/net_utils.cpp
    src/net/mdns_publisher.cpp
    src/net/rtsp_server.cpp
    src/protocol/airplay_capabilities.cpp
    src/protocol/pairing.cpp
    src/protocol/fairplay_v3.cpp
    src/video/d3d11_window.cpp
    src/video/mirror_decoder.cpp
    src/audio/audio_player.cpp
    src/audio/smtc_controller.cpp
)

target_include_directories(AirpWin PRIVATE
    src
    ${LIBPLIST_INCLUDE_DIR}
    ${FFMPEG_INCLUDE_DIR}
)

target_compile_definitions(AirpWin PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
)

if(MSVC)
    target_compile_options(AirpWin PRIVATE /W4 /permissive- /utf-8 /EHsc)
endif()

target_link_libraries(AirpWin PRIVATE
    playfair
    OpenSSL::Crypto
    ${LIBPLIST_LIBRARY}
    ${AVCODEC_LIB}
    ${AVUTIL_LIB}
    ${SWSCALE_LIB}
    ${SWRESAMPLE_LIB}
    d3d11
    dxgi
    d3dcompiler
    d2d1
    dwrite
    dwmapi
    shell32
    winhttp
    winmm
    runtimeobject
    ws2_32
    dnsapi
    iphlpapi
    bcrypt
)

# Copy FFmpeg runtime DLLs next to AirpWin.exe
file(GLOB FFMPEG_DLLS "${FFMPEG_ROOT}/bin/*.dll")
foreach(dll ${FFMPEG_DLLS})
    add_custom_command(TARGET AirpWin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${dll}" "$<TARGET_FILE_DIR:AirpWin>"
    )
endforeach()
