# Steam2Quest SteamVR driver. Runs inside the Steam Frame userland (aarch64
# Linux) on the Quest; also builds for x86_64 Linux desktops for development.
cmake_minimum_required(VERSION 3.16)
project(driver_steam2quest LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

if(NOT TARGET s2q_bridge)
  add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../bridge ${CMAKE_BINARY_DIR}/bridge)
endif()
set(OPENVR_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/openvr)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
  set(S2Q_STEAMVR_PLATFORM linuxarm64)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
  set(S2Q_STEAMVR_PLATFORM linux64)
else()
  message(FATAL_ERROR "unsupported processor ${CMAKE_SYSTEM_PROCESSOR}")
endif()

set(S2Q_DRIVER_DIR ${CMAKE_BINARY_DIR}/steam2quest)

add_library(driver_steam2quest SHARED
  src/driver_main.cpp
  src/device_provider.cpp
  src/hmd.cpp
  src/controller.cpp)
target_include_directories(driver_steam2quest PRIVATE src ${OPENVR_INCLUDE_DIR})
target_link_libraries(driver_steam2quest PRIVATE s2q_bridge)
target_compile_options(driver_steam2quest PRIVATE -Wall -Wextra -Wno-unused-parameter)
# Only HmdDriverFactory is exported; bundle the C++ runtime so the driver does
# not depend on the guest's libstdc++ version.
target_link_options(driver_steam2quest PRIVATE
  -static-libstdc++ -static-libgcc
  -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/exports.map
  -Wl,--no-undefined)
set_target_properties(driver_steam2quest PROPERTIES
  PREFIX ""
  LIBRARY_OUTPUT_DIRECTORY ${S2Q_DRIVER_DIR}/bin/${S2Q_STEAMVR_PLATFORM})

# Lay out the driver folder exactly as SteamVR expects it.
add_custom_command(TARGET driver_steam2quest POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          ${CMAKE_CURRENT_SOURCE_DIR}/steam2quest ${S2Q_DRIVER_DIR})

install(DIRECTORY ${S2Q_DRIVER_DIR}/ DESTINATION steam2quest USE_SOURCE_PERMISSIONS)

option(S2Q_DRIVER_TESTS "Build driver unit tests" ON)
if(S2Q_DRIVER_TESTS AND NOT CMAKE_CROSSCOMPILING)
  enable_testing()
  add_executable(test_pose tests/test_pose.cpp)
  target_include_directories(test_pose PRIVATE src ${OPENVR_INCLUDE_DIR})
  target_link_libraries(test_pose PRIVATE s2q_bridge)
  add_test(NAME pose COMMAND test_pose)

  # Loads the real driver .so through a stand-in for SteamVR's vrserver.
  add_executable(fake_vrserver tests/fake_vrserver.cpp)
  target_include_directories(fake_vrserver PRIVATE ${OPENVR_INCLUDE_DIR})
  target_link_libraries(fake_vrserver PRIVATE s2q_bridge ${CMAKE_DL_LIBS})
  add_dependencies(fake_vrserver driver_steam2quest)
  add_test(NAME driver_in_fake_vrserver
           COMMAND fake_vrserver $<TARGET_FILE:driver_steam2quest>)
endif()
