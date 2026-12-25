cmake_minimum_required(VERSION 3.16)
project(tr_linux C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(X11 REQUIRED x11)
pkg_check_modules(XEXT REQUIRED xext)
pkg_check_modules(XFIXES REQUIRED xfixes)
pkg_check_modules(XDAMAGE REQUIRED xdamage)
pkg_check_modules(XRANDR REQUIRED xrandr)
pkg_check_modules(X264 REQUIRED x264)
pkg_check_modules(ALSA REQUIRED alsa)
pkg_check_modules(OPUS REQUIRED opus)
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)
find_library(M_LIB m)

# Xtst may lack pkg-config .pc on some Linux distros; search standard library paths.
find_library(XTST_LIB NAMES Xtst)
if(NOT XTST_LIB)
  set(XTST_LIB Xtst)
endif()
message(STATUS "XTST_LIB=${XTST_LIB}")

# --- tr_media (module 2) ---
add_library(tr_media STATIC tr_media.c tr_media.h tr_tile.c tr_tile.h tr_media_vaapi.c tr_media_vaapi.h)
target_include_directories(tr_media PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
  ${X11_INCLUDE_DIRS} ${XEXT_INCLUDE_DIRS} ${XFIXES_INCLUDE_DIRS}
  ${XDAMAGE_INCLUDE_DIRS} ${XRANDR_INCLUDE_DIRS} ${X264_INCLUDE_DIRS} ${ALSA_INCLUDE_DIRS})
target_link_libraries(tr_media PUBLIC
  ${X11_LIBRARIES} ${XEXT_LIBRARIES} ${XFIXES_LIBRARIES}
  ${XDAMAGE_LIBRARIES} ${XRANDR_LIBRARIES} ${X264_LIBRARIES} ${ALSA_LIBRARIES}
  ${XTST_LIB} ZLIB::ZLIB ${CMAKE_DL_LIBS} Threads::Threads)
if(M_LIB)
  target_link_libraries(tr_media PUBLIC ${M_LIB})
endif()
if(NOT MSVC)
  target_compile_options(tr_media PRIVATE -Wall -Wextra -Werror)
endif()

add_executable(tr_media_test tr_media_test.c)
target_link_libraries(tr_media_test PRIVATE tr_media)

add_executable(tr_capture_bounds_test tr_capture_bounds_test.c)
target_link_libraries(tr_capture_bounds_test PRIVATE tr_media)

add_executable(tr_media_idle_test tr_media_idle_test.c)
target_link_libraries(tr_media_idle_test PRIVATE tr_media Threads::Threads)
if(NOT MSVC)
  target_compile_options(tr_media_idle_test PRIVATE -Wall -Wextra -Werror)
endif()

add_executable(tr_tile_test tr_tile_test.c)
target_link_libraries(tr_tile_test PRIVATE tr_media ZLIB::ZLIB Threads::Threads)
if(NOT MSVC)
  target_compile_options(tr_tile_test PRIVATE -Wall -Wextra -Werror)
endif()

add_executable(tr_cursor_test tr_cursor_test.c)
target_link_libraries(tr_cursor_test PRIVATE tr_media ZLIB::ZLIB Threads::Threads)
if(M_LIB)
  target_link_libraries(tr_cursor_test PRIVATE ${M_LIB})
endif()
if(NOT MSVC)
  target_compile_options(tr_cursor_test PRIVATE -Wall -Wextra -Werror)
endif()

enable_testing()
add_test(NAME tr_media_test COMMAND tr_media_test)
add_test(NAME tr_capture_bounds_test COMMAND tr_capture_bounds_test)
add_test(NAME tr_media_idle_test COMMAND tr_media_idle_test)
add_test(NAME tr_tile_test COMMAND tr_tile_test)
add_test(NAME tr_cursor_test COMMAND tr_cursor_test)

# --- tr_audio (module audio) ---
add_library(tr_audio STATIC tr_audio.c tr_audio.h)
target_include_directories(tr_audio PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${ALSA_INCLUDE_DIRS} ${OPUS_INCLUDE_DIRS})
target_link_libraries(tr_audio PUBLIC ${ALSA_LIBRARIES} ${OPUS_LIBRARIES} Threads::Threads)
if(M_LIB)
  target_link_libraries(tr_audio PUBLIC ${M_LIB})
endif()

add_executable(tr_audio_e2e test_audio_e2e.c)
target_link_libraries(tr_audio_e2e PRIVATE tr_audio)

# --- tailrtc + host (module 3) ---
set(TAILRTC_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../tailrtc" CACHE PATH "tailrtc source dir")
if(EXISTS "${TAILRTC_SRC_DIR}/CMakeLists.txt")
  if(NOT DEFINED TAILRTC_CRYPTO_BACKEND OR "${TAILRTC_CRYPTO_BACKEND}" STREQUAL "")
    set(TAILRTC_CRYPTO_BACKEND "openssl" CACHE STRING "Crypto/DTLS backend: mbedtls or openssl" FORCE)
  endif()
  set(TAILRTC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(TAILRTC_ENABLE_SANITIZERS OFF CACHE BOOL "" FORCE)
  add_subdirectory(${TAILRTC_SRC_DIR} ${CMAKE_BINARY_DIR}/tailrtc EXCLUDE_FROM_ALL)

  add_executable(trlinux host/main.c host/httpd.c host/httpd.h
    host/clipboard.c host/clipboard.h
    host/x11_text.c host/x11_text.h)
  target_include_directories(trlinux PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${TAILRTC_SRC_DIR}/include ${X11_INCLUDE_DIRS})
  target_link_libraries(trlinux PRIVATE tr_media tr_audio tailrtc Threads::Threads)
  if(M_LIB)
    target_link_libraries(trlinux PRIVATE ${M_LIB})
  endif()
  if(NOT MSVC)
    target_compile_options(trlinux PRIVATE -Wall -Wextra -Werror)
  endif()

  # E2E peer helper (ICE+DTLS peer used by HOST-E2E). Uses tailrtc internals.
  set(E2E_PEER_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../tests/e2e/e2e_peer.c")
  if(EXISTS "${E2E_PEER_SRC}")
    add_executable(e2e_peer ${E2E_PEER_SRC})
    target_include_directories(e2e_peer PRIVATE ${TAILRTC_SRC_DIR}/include ${TAILRTC_SRC_DIR}/src)
    target_link_libraries(e2e_peer PRIVATE tailrtc Threads::Threads)
    if(M_LIB)
      target_link_libraries(e2e_peer PRIVATE ${M_LIB})
    endif()
  else()
    message(WARNING "e2e_peer source not found: ${E2E_PEER_SRC}")
  endif()

  # DC/browser e2e helpers (xqptr + dcpeer). dcpeer uses tailrtc internals.
  set(XQPTR_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../tests/e2e/xqptr.c")
  if(EXISTS "${XQPTR_SRC}")
    add_executable(xqptr ${XQPTR_SRC})
    target_include_directories(xqptr PRIVATE ${X11_INCLUDE_DIRS})
    target_link_libraries(xqptr PRIVATE ${X11_LIBRARIES})
  endif()
  set(DCPEER_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../tests/e2e/dcpeer.c")
  if(EXISTS "${DCPEER_SRC}")
    add_executable(dcpeer ${DCPEER_SRC})
    target_include_directories(dcpeer PRIVATE ${TAILRTC_SRC_DIR}/include ${TAILRTC_SRC_DIR}/src)
    target_link_libraries(dcpeer PRIVATE tailrtc Threads::Threads)
    if(M_LIB)
      target_link_libraries(dcpeer PRIVATE ${M_LIB})
    endif()
  endif()

  # CLIP-E2E helper (X11 clipboard probe).
  set(XSEL_PROBE_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../tests/e2e/xsel_probe.c")
  if(EXISTS "${XSEL_PROBE_SRC}")
    add_executable(xsel_probe ${XSEL_PROBE_SRC})
    target_include_directories(xsel_probe PRIVATE ${X11_INCLUDE_DIRS})
    target_link_libraries(xsel_probe PRIVATE ${X11_LIBRARIES})
  endif()

  # IME-E2E helpers: xsink (Xlib text sink) + ime_dcpeer (JSON-sending peer).
  set(XSINK_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../tests/e2e/xsink.c")
  if(EXISTS "${XSINK_SRC}")
    add_executable(xsink ${XSINK_SRC})
    target_include_directories(xsink PRIVATE ${X11_INCLUDE_DIRS})
    target_link_libraries(xsink PRIVATE ${X11_LIBRARIES})
  endif()
  set(IME_DCPEER_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../tests/e2e/ime_dcpeer.c")
  if(EXISTS "${IME_DCPEER_SRC}")
    add_executable(ime_dcpeer ${IME_DCPEER_SRC})
    target_include_directories(ime_dcpeer PRIVATE ${TAILRTC_SRC_DIR}/include ${TAILRTC_SRC_DIR}/src)
    target_link_libraries(ime_dcpeer PRIVATE tailrtc Threads::Threads)
    if(M_LIB)
      target_link_libraries(ime_dcpeer PRIVATE ${M_LIB})
    endif()
  endif()
else()
  message(WARNING "TAILRTC_SRC_DIR not found: ${TAILRTC_SRC_DIR}; skipping trlinux host")
endif()
