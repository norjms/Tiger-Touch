# Tiger Touch for Linux (Raspberry Pi, or a desktop window for trying it out).
#
#   cmake -S pi -B build-desktop -G Ninja            # SDL window on a PC
#   cmake -S pi -B build-pi -G Ninja -DTT_SDL=OFF -DCMAKE_INSTALL_PREFIX=/usr
#   pi/packaging/build-deb.sh build-pi               # the .deb for the Pi
#
# The Pi package is built on arm64 itself (CI uses an arm64 runner with a
# Debian bookworm container, the base of Raspberry Pi OS); see pi/docs/building.md.
#
# The firmware's own sources (firmware/main) are built unchanged, apart from
# net/wifi_mgr.c and net/ota.c, which have Linux versions in pi/src, and
# net/tz.c, which pi/src/tz_linux.c builds with the machine's own zone put
# first. The ESP-IDF and FreeRTOS calls they make land on the stand-ins in
# pi/compat; the PandaTouch board library is replaced by pi/board.
cmake_minimum_required(VERSION 3.20)
project(tiger_touch_linux C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

get_filename_component(TT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
set(FW "${TT_ROOT}/firmware/main")

# ---- version: the firmware's, with the Pi release number after it ----------
file(STRINGS "${TT_ROOT}/firmware/CMakeLists.txt" _ver REGEX "set\\(PROJECT_VER")
string(REGEX MATCH "\"([^\"]+)\"" _m "${_ver}")
set(FW_VERSION "${CMAKE_MATCH_1}")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/PI_RELEASE" PI_RELEASE)
string(STRIP "${PI_RELEASE}" PI_RELEASE)
# FORCE and the configure dependencies: raising PI_RELEASE (or the firmware's
# version) updates an existing build folder too, not only a fresh one.
set(TT_VERSION "${FW_VERSION}-pi.${PI_RELEASE}" CACHE STRING "Version shown in Settings and used for updates" FORCE)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/PI_RELEASE" "${TT_ROOT}/firmware/CMakeLists.txt")
set(TT_UPDATE_REPO "norjms/Tiger-Touch" CACHE STRING "GitHub repository whose pi-v releases the screen offers")
message(STATUS "Tiger Touch ${TT_VERSION}")

# ---- options -------------------------------------------------------------------
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 IMPORTED_TARGET sdl2)
pkg_check_modules(LIBDRM IMPORTED_TARGET libdrm)
set(_sdl_default OFF)
if(SDL2_FOUND)
    set(_sdl_default ON)
endif()
set(_drm_default OFF)
if(LIBDRM_FOUND)
    set(_drm_default ON)
endif()
option(TT_SDL "Desktop window (SDL2)" ${_sdl_default})
option(TT_DRM "DRM/KMS picture" ${_drm_default})
option(TT_FBDEV "Framebuffer picture (/dev/fb0)" ON)
option(TT_EVDEV "Touch screen through evdev" ON)
option(TT_NFC "USB NFC readers (PC/SC and libnfc)" ON)
# A chip read from a file (TT_NFC_FAKE), for trying the spool card on a desktop.
# Not in the Pi package: a device takes its chips from the reader only.
option(TT_NFC_TEST_CHIP "Spool card test chips from a file" ${TT_SDL})

# ---- third-party sources -------------------------------------------------------
# Pinned. To build without a network, point FETCHCONTENT_SOURCE_DIR_<NAME> at a
# copy, e.g. -DFETCHCONTENT_SOURCE_DIR_LVGL=/src/lvgl.
include(FetchContent)
FetchContent_Declare(lvgl GIT_REPOSITORY https://github.com/lvgl/lvgl.git GIT_TAG v9.6.0 GIT_SHALLOW ON
    SOURCE_DIR "${CMAKE_BINARY_DIR}/deps/lvgl")
FetchContent_Declare(mbedtls GIT_REPOSITORY https://github.com/Mbed-TLS/mbedtls.git GIT_TAG v3.6.4 GIT_SHALLOW ON
    SOURCE_DIR "${CMAKE_BINARY_DIR}/deps/mbedtls")
FetchContent_Declare(cjson GIT_REPOSITORY https://github.com/DaveGamble/cJSON.git GIT_TAG v1.7.18 GIT_SHALLOW ON
    SOURCE_DIR "${CMAKE_BINARY_DIR}/deps/cjson")
FetchContent_GetProperties(lvgl)
if(NOT lvgl_POPULATED)
    FetchContent_Populate(lvgl)
endif()
FetchContent_GetProperties(cjson)
if(NOT cjson_POPULATED)
    FetchContent_Populate(cjson)
endif()

# mbed TLS 3.6: the drivers use its TLS (Anycubic) and certificate calls; the
# distributions ship 2.28, which lacks some of them, so it is built here.
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
set(GEN_FILES OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(mbedtls)

# ---- LVGL ----------------------------------------------------------------------
set(TT_LV_DEFS
    LV_CONF_INCLUDE_SIMPLE
    LV_LVGL_H_INCLUDE_SIMPLE
    TT_LV_SDL=$<BOOL:${TT_SDL}>
    TT_LV_DRM=$<BOOL:${TT_DRM}>
    TT_LV_FBDEV=$<BOOL:${TT_FBDEV}>
    TT_LV_EVDEV=$<BOOL:${TT_EVDEV}>)
file(GLOB_RECURSE LVGL_SRCS CONFIGURE_DEPENDS "${lvgl_SOURCE_DIR}/src/*.c")
add_library(lvgl STATIC ${LVGL_SRCS})
get_filename_component(LVGL_PARENT "${lvgl_SOURCE_DIR}" DIRECTORY)
target_include_directories(lvgl PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" "${lvgl_SOURCE_DIR}" "${LVGL_PARENT}")
target_compile_definitions(lvgl PUBLIC ${TT_LV_DEFS})
target_compile_options(lvgl PRIVATE -w)
if(TT_SDL)
    target_link_libraries(lvgl PUBLIC PkgConfig::SDL2)
endif()
if(TT_DRM)
    target_link_libraries(lvgl PUBLIC PkgConfig::LIBDRM)
endif()

add_library(cjson STATIC "${cjson_SOURCE_DIR}/cJSON.c")
target_include_directories(cjson PUBLIC "${cjson_SOURCE_DIR}")

# ---- the program --------------------------------------------------------------
set(FW_SRCS
    main.c settings.c demo_mode.c i18n.c
    net/cloud.c net/http_lite.c net/lan_mode.c
    drivers/drivers.c drivers/links.c drivers/k2_client.c drivers/drv_bambu.c
    drivers/drv_prusa.c drivers/drv_anycubic.c drivers/drv_klipper.c
    drivers/drv_octoprint.c drivers/drv_flashforge.c drivers/drv_elegoo.c
    drivers/drv_elegoo_sdcp.c drivers/drv_snapmaker.c drivers/ws_rx.c drivers/mqtt_rx.c
    ui/screen.c ui/ui_setup.c ui/ui_settings.c ui/ui_onboard.c ui/ui_dashboard.c
    ui/ui_wifi.c ui/ui_cards.c ui/ui_job.c ui/brand_logos.c ui/pictos.c ui/ui_tile.c
    ui/boot_splash.c
    ui/fonts/font_ui_14.c ui/fonts/font_ui_16.c ui/fonts/font_ui_20.c
    ui/fonts/font_ui_24.c ui/fonts/font_icon_32.c)
list(TRANSFORM FW_SRCS PREPEND "${FW}/")

file(GLOB COMPAT_SRCS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/compat/src/*.c")
list(REMOVE_ITEM COMPAT_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/compat/src/strl.c")
include(CheckSymbolExists)
set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
check_symbol_exists(strlcpy "string.h" HAVE_STRLCPY)
set(PI_SRCS
    src/main_linux.c src/tt_conf.c src/run_cmd.c src/wifi_mgr_linux.c src/ota_linux.c src/tz_linux.c
    board/src/board_linux.c
    nfc/tigertag.c nfc/tigertag_ids.c nfc/nfc_usb.c
    ui/spool_card.c
    ui/fonts/font_cjk_extra_14.c ui/fonts/font_cjk_extra_16.c
    ui/fonts/font_cjk_extra_20.c ui/fonts/font_cjk_extra_24.c)

find_package(Threads REQUIRED)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
pkg_check_modules(MOSQUITTO REQUIRED IMPORTED_TARGET libmosquitto)
pkg_check_modules(OPENSSL REQUIRED IMPORTED_TARGET openssl)

# What every program built from the firmware sources shares.
function(tt_firmware_target target)
    target_include_directories(${target} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/compat/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/board/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/nfc"
        "${CMAKE_CURRENT_SOURCE_DIR}/ui"
        "${FW}" "${FW}/drivers" "${FW}/net" "${FW}/ui")
    target_compile_definitions(${target} PRIVATE TT_VERSION="${TT_VERSION}" TT_UPDATE_REPO="${TT_UPDATE_REPO}" _GNU_SOURCE)
    if(NOT HAVE_STRLCPY)
        target_sources(${target} PRIVATE compat/src/strl.c)
        target_compile_options(${target} PRIVATE -include "${CMAKE_CURRENT_SOURCE_DIR}/compat/include/tt_strl.h")
    endif()
    # The firmware's own warnings (firmware/main/CMakeLists.txt).
    target_compile_options(${target} PRIVATE
        -Wall -Wextra
        -Wno-unused-parameter -Wno-sign-compare -Wno-enum-conversion)
    target_link_libraries(${target} PRIVATE
        lvgl cjson mbedtls mbedx509 mbedcrypto
        PkgConfig::CURL PkgConfig::MOSQUITTO PkgConfig::OPENSSL
        Threads::Threads m)
endfunction()

add_executable(tiger-touch ${FW_SRCS} ${COMPAT_SRCS} ${PI_SRCS})
tt_firmware_target(tiger-touch)
if(TT_NFC_TEST_CHIP)
    target_compile_definitions(tiger-touch PRIVATE TT_NFC_TEST_CHIP=1)
endif()

# tests/drivercheck: runs one HTTP printer driver against tests/printer_stubs.py,
# without the screen. Built on request (make drivercheck), never installed.
set(CHECK_SRCS ${FW_SRCS} ${COMPAT_SRCS} ${PI_SRCS})
list(REMOVE_ITEM CHECK_SRCS "${FW}/main.c" src/main_linux.c)
add_executable(drivercheck EXCLUDE_FROM_ALL ${CHECK_SRCS} tests/drivercheck.c)
tt_firmware_target(drivercheck)

# USB NFC readers: PC/SC first (pcscd and its CCID driver, which covers the
# ACR122U), libnfc as the fallback. Without either, nfc/nfc_usb.c still builds
# and only the desktop build's test chip (TT_NFC_FAKE) works.
if(TT_NFC)
    pkg_check_modules(PCSC IMPORTED_TARGET libpcsclite)
    pkg_check_modules(LIBNFC IMPORTED_TARGET libnfc)
    foreach(t tiger-touch drivercheck)
        if(PCSC_FOUND)
            target_link_libraries(${t} PRIVATE PkgConfig::PCSC)
            target_compile_definitions(${t} PRIVATE TT_NFC_PCSC=1)
        endif()
        if(LIBNFC_FOUND)
            target_link_libraries(${t} PRIVATE PkgConfig::LIBNFC)
            target_compile_definitions(${t} PRIVATE TT_NFC_LIBNFC=1)
        endif()
    endforeach()
endif()

# tests: the chip decoder, with the TigerTag guide's own examples.
enable_testing()
add_executable(test_tigertag tests/test_tigertag.c nfc/tigertag.c nfc/tigertag_ids.c)
target_include_directories(test_tigertag PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/nfc")
target_compile_options(test_tigertag PRIVATE -Wall -Wextra)
target_link_libraries(test_tigertag PRIVATE cjson PkgConfig::OPENSSL)
add_test(NAME tigertag COMMAND test_tigertag)

# tests: the time zone, the machine's own before the firmware's country rule.
add_executable(test_tz tests/test_tz.c src/tz_linux.c)
target_include_directories(test_tz PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/compat/include" "${CMAKE_CURRENT_SOURCE_DIR}/src" "${FW}" "${FW}/net")
target_compile_definitions(test_tz PRIVATE _GNU_SOURCE)
target_compile_options(test_tz PRIVATE -Wall -Wextra -Wno-unused-parameter)
if(NOT HAVE_STRLCPY)
    target_sources(test_tz PRIVATE compat/src/strl.c)
    target_compile_options(test_tz PRIVATE -include "${CMAKE_CURRENT_SOURCE_DIR}/compat/include/tt_strl.h")
endif()
add_test(NAME tz COMMAND test_tz)

# Only these go in the package (mbed TLS has install rules of its own: cmake --install --component tiger-touch).
include(GNUInstallDirs)
install(TARGETS tiger-touch RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT tiger-touch)
configure_file(packaging/tiger-touch-update.in tiger-touch-update @ONLY)
install(PROGRAMS "${CMAKE_CURRENT_BINARY_DIR}/tiger-touch-update" DESTINATION ${CMAKE_INSTALL_PREFIX}/lib/tiger-touch COMPONENT tiger-touch)
install(FILES packaging/tiger-touch.service packaging/tiger-touch-update.service packaging/tiger-touch-update.path
    DESTINATION ${CMAKE_INSTALL_PREFIX}/lib/systemd/system COMPONENT tiger-touch)
install(FILES packaging/50-tiger-touch.rules DESTINATION ${CMAKE_INSTALL_DATADIR}/polkit-1/rules.d COMPONENT tiger-touch)
install(FILES packaging/tiger-touch.conf DESTINATION ${CMAKE_INSTALL_FULL_SYSCONFDIR}/tiger-touch COMPONENT tiger-touch)
install(FILES packaging/tiger-touch-nfc.conf DESTINATION ${CMAKE_INSTALL_FULL_SYSCONFDIR}/modprobe.d COMPONENT tiger-touch)
