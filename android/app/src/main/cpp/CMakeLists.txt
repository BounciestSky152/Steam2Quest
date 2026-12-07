# Native side of the Quest app: the OpenXR session and the bridge host.
cmake_minimum_required(VERSION 3.22.1)
project(s2q_xr LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(OpenXR REQUIRED CONFIG)

add_library(native_app_glue STATIC
  ${ANDROID_NDK}/sources/android/native_app_glue/android_native_app_glue.c)
target_include_directories(native_app_glue PUBLIC
  ${ANDROID_NDK}/sources/android/native_app_glue)

# The bridge library is shared with the SteamVR driver.
set(S2Q_REPO_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../../../../..)
add_subdirectory(${S2Q_REPO_ROOT}/bridge ${CMAKE_BINARY_DIR}/bridge)

add_library(s2q_xr SHARED xr_main.cpp)
target_compile_options(s2q_xr PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(s2q_xr PRIVATE
  native_app_glue s2q_bridge OpenXR::openxr_loader OpenXR::headers
  android log EGL GLESv3)
target_link_options(s2q_xr PRIVATE
  -u ANativeActivity_onCreate
  -Wl,-z,max-page-size=16384)
