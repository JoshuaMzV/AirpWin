cmake_minimum_required(VERSION 3.16)
project(AirpWinLinux LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm")
    add_compile_options(-O3 -mcpu=cortex-a7 -mfpu=neon-vfpv4)
endif()

find_package(PkgConfig REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

pkg_check_modules(AVAHI REQUIRED avahi-client)
pkg_check_modules(ALSA REQUIRED alsa)
pkg_check_modules(PLIST REQUIRED libplist-2.0)
pkg_check_modules(FFMPEG REQUIRED libavcodec libavutil libswresample libswscale)
pkg_check_modules(DRM REQUIRED libdrm)

add_library(playfair STATIC
    ../third_party/playfair/hand_garble.c
    ../third_party/playfair/modified_md5.c
    ../third_party/playfair/omg_hax.c
    ../third_party/playfair/playfair.c
    ../third_party/playfair/sap_hash.c
)
target_include_directories(playfair PUBLIC ../third_party/playfair)

add_executable(airpwin-audio
    main_linux.cpp
    mdns_avahi.cpp
    audio_alsa.cpp
    video_drm.cpp
    ../src/protocol/airplay_capabilities.cpp
    ../src/protocol/pairing.cpp
    ../src/protocol/fairplay_v3.cpp
)

target_include_directories(airpwin-audio PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ../src
    ../third_party/playfair
    ${AVAHI_INCLUDE_DIRS}
    ${ALSA_INCLUDE_DIRS}
    ${PLIST_INCLUDE_DIRS}
    ${FFMPEG_INCLUDE_DIRS}
    ${DRM_INCLUDE_DIRS}
)

target_link_libraries(airpwin-audio PRIVATE
    playfair
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
    ${AVAHI_LIBRARIES}
    ${ALSA_LIBRARIES}
    ${PLIST_LIBRARIES}
    ${FFMPEG_LIBRARIES}
    ${DRM_LIBRARIES}
)
