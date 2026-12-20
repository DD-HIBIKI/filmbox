cmake_minimum_required(VERSION 3.16)
project(FilmBoxNative VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(FB_HOST_TESTS_ONLY "Build portable unit tests without libcamera/turbojpeg/EGL" OFF)

find_package(Threads REQUIRED)

if(MSVC)
  set(FB_WARN_FLAGS /W4 /utf-8 /permissive-)
  set(FB_OPT2_FLAGS $<$<NOT:$<CONFIG:Debug>>:/O2>)
  set(FB_OPT3_FLAGS $<$<NOT:$<CONFIG:Debug>>:/O2>)
  set(FB_TEST_FLAGS /W4 /utf-8 /permissive- /UNDEBUG)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX)
else()
  set(FB_WARN_FLAGS -Wall -Wextra -Wpedantic)
  set(FB_OPT2_FLAGS -O2)
  set(FB_OPT3_FLAGS -O3)
  set(FB_TEST_FLAGS -Wall -Wextra -Wpedantic -UNDEBUG)
endif()

add_library(fb_core INTERFACE)
target_include_directories(fb_core INTERFACE src)

add_library(fb_lut STATIC src/fb_lut.cpp src/fb_film_cpu.cpp)
target_link_libraries(fb_lut PUBLIC fb_core Threads::Threads)
target_compile_options(fb_lut PRIVATE ${FB_OPT3_FLAGS} ${FB_WARN_FLAGS})

if(NOT FB_HOST_TESTS_ONLY)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(CAMERA REQUIRED IMPORTED_TARGET libcamera>=0.8)
  pkg_check_modules(TURBOJPEG REQUIRED IMPORTED_TARGET libturbojpeg)
  pkg_check_modules(EGL REQUIRED IMPORTED_TARGET egl)
  pkg_check_modules(GLESV2 REQUIRED IMPORTED_TARGET glesv2)

  add_library(fb_jpeg STATIC src/fb_jpeg.cpp)
  target_link_libraries(fb_jpeg PUBLIC fb_core PkgConfig::TURBOJPEG)
  target_compile_options(fb_jpeg PRIVATE ${FB_OPT2_FLAGS} ${FB_WARN_FLAGS})

  add_library(fb_gpu STATIC src/fb_film_gpu.cpp)
  target_link_libraries(fb_gpu PUBLIC fb_core fb_lut PkgConfig::EGL PkgConfig::GLESV2 ${CMAKE_DL_LIBS})
  target_compile_options(fb_gpu PRIVATE ${FB_OPT3_FLAGS} ${FB_WARN_FLAGS})

  add_executable(filmbox-native
    src/main.cpp
    src/fb_camera.cpp
    src/fb_gallery.cpp
    src/fb_wifi_share.cpp
    src/fb_video.cpp
  )
  target_link_libraries(filmbox-native PRIVATE
    fb_core
    fb_lut
    fb_gpu
    fb_jpeg
    PkgConfig::CAMERA
    PkgConfig::TURBOJPEG
    Threads::Threads
  )
  target_compile_options(filmbox-native PRIVATE ${FB_OPT2_FLAGS} ${FB_WARN_FLAGS})
  # Explicit target only. Never start a LAN listener during ordinary ctest.
  add_executable(live_fixture EXCLUDE_FROM_ALL tests/live_fixture.cpp src/fb_wifi_share.cpp src/fb_gallery.cpp)
  target_link_libraries(live_fixture PRIVATE fb_core fb_lut fb_jpeg PkgConfig::TURBOJPEG Threads::Threads)
endif()

enable_testing()

add_executable(settings_tests tests/settings_tests.cpp)
target_link_libraries(settings_tests PRIVATE fb_core)
target_compile_options(settings_tests PRIVATE ${FB_TEST_FLAGS})
add_test(NAME settings_tests COMMAND settings_tests)

add_executable(geometry_tests tests/geometry_tests.cpp)
target_link_libraries(geometry_tests PRIVATE fb_core)
target_compile_options(geometry_tests PRIVATE ${FB_TEST_FLAGS})
add_test(NAME geometry_tests COMMAND geometry_tests)

add_executable(canvas_tests tests/canvas_tests.cpp)
target_link_libraries(canvas_tests PRIVATE fb_core)
target_compile_options(canvas_tests PRIVATE ${FB_TEST_FLAGS})
add_test(NAME canvas_tests COMMAND canvas_tests)

add_executable(lut_tests tests/lut_tests.cpp)
target_link_libraries(lut_tests PRIVATE fb_core fb_lut)
target_compile_options(lut_tests PRIVATE ${FB_TEST_FLAGS})
add_test(NAME lut_tests COMMAND lut_tests)

add_executable(qr_tests tests/qr_tests.cpp)
target_link_libraries(qr_tests PRIVATE fb_core)
target_compile_options(qr_tests PRIVATE ${FB_TEST_FLAGS})
add_test(NAME qr_tests COMMAND qr_tests)

add_executable(hdr_tests tests/hdr_tests.cpp)
target_link_libraries(hdr_tests PRIVATE fb_core Threads::Threads)
target_compile_options(hdr_tests PRIVATE ${FB_TEST_FLAGS})
add_test(NAME hdr_tests COMMAND hdr_tests)

add_executable(imu_tests tests/imu_tests.cpp)
target_link_libraries(imu_tests PRIVATE fb_core Threads::Threads)
target_compile_options(imu_tests PRIVATE ${FB_TEST_FLAGS})
add_test(NAME imu_tests COMMAND imu_tests)

add_executable(live_tests tests/live_tests.cpp)
target_link_libraries(live_tests PRIVATE fb_core)
target_compile_options(live_tests PRIVATE ${FB_TEST_FLAGS})
add_test(NAME live_tests COMMAND live_tests)

add_executable(pair_tests tests/pair_tests.cpp)
target_link_libraries(pair_tests PRIVATE fb_core)
target_compile_options(pair_tests PRIVATE ${FB_TEST_FLAGS})
add_test(NAME pair_tests COMMAND pair_tests)

if(WIN32)
  set(FB_TEST_TMP_DIR "${CMAKE_CURRENT_BINARY_DIR}/test_tmp")
  file(MAKE_DIRECTORY "${FB_TEST_TMP_DIR}")
  set_tests_properties(settings_tests lut_tests hdr_tests imu_tests PROPERTIES
    ENVIRONMENT "TEMP=${FB_TEST_TMP_DIR};TMP=${FB_TEST_TMP_DIR}")
endif()
