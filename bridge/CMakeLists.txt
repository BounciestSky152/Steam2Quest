# Steam2Quest bridge: shared by the Quest app (host) and the SteamVR driver (guest).
cmake_minimum_required(VERSION 3.16)
project(s2q_bridge LANGUAGES C CXX)

add_library(s2q_bridge STATIC
  src/socket_util.cpp
  src/bridge_client.cpp
  src/bridge_server.cpp)
target_include_directories(s2q_bridge PUBLIC include)
target_compile_features(s2q_bridge PUBLIC cxx_std_17)
set_target_properties(s2q_bridge PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(NOT MSVC)
  target_compile_options(s2q_bridge PRIVATE -Wall -Wextra)
endif()
find_package(Threads REQUIRED)
target_link_libraries(s2q_bridge PUBLIC Threads::Threads)

option(S2Q_BRIDGE_TOOLS "Build the bridge test and simulator" ON)
if(S2Q_BRIDGE_TOOLS AND NOT ANDROID)
  add_executable(s2q-bridge-sim tools/s2q_bridge_sim.cpp)
  target_link_libraries(s2q-bridge-sim PRIVATE s2q_bridge m)

  # Runs inside the guest to check that the app's bridge is reachable.
  add_executable(s2q-bridge-probe tools/s2q_bridge_probe.cpp)
  target_link_libraries(s2q-bridge-probe PRIVATE s2q_bridge)

  # Static tools run in any rootfs (the PRoot test rootfs, the Frame userland).
  option(S2Q_STATIC_TOOLS "Link the bridge simulator and probe statically" OFF)
  if(S2Q_STATIC_TOOLS)
    target_link_options(s2q-bridge-sim PRIVATE -static)
    target_link_options(s2q-bridge-probe PRIVATE -static)
  endif()

  # The protocol header must also compile as plain C (static asserts included).
  add_library(s2q_bridge_c_check OBJECT tests/c_check.c)
  target_include_directories(s2q_bridge_c_check PRIVATE include)

  add_executable(test_bridge tests/test_bridge.cpp)
  target_link_libraries(test_bridge PRIVATE s2q_bridge)
  enable_testing()
  add_test(NAME bridge COMMAND test_bridge)
  # The probe's test picture, sent to the simulator.
  add_test(NAME bridge_picture
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/picture_test.sh
                   $<TARGET_FILE:s2q-bridge-sim> $<TARGET_FILE:s2q-bridge-probe>)
  set_tests_properties(bridge_picture PROPERTIES TIMEOUT 60)
endif()
