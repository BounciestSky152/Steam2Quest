# Steam2Quest compositor capture layer: a Vulkan layer loaded into SteamVR's
# vrcompositor inside the guest. Builds for aarch64 (the Quest) and x86_64
# Linux (tests, with Mesa's lavapipe).
cmake_minimum_required(VERSION 3.16)
project(s2q_capture_layer LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

if(NOT TARGET s2q_bridge)
  set(S2Q_BRIDGE_TOOLS OFF CACHE BOOL "" FORCE)
  add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../bridge ${CMAKE_BINARY_DIR}/bridge)
endif()

# Only the Vulkan headers are needed: the layer is called by the loader and
# never links it. They are copied out of the host's include directory so that
# a cross build doesn't put the host's /usr/include on its search path.
find_path(VULKAN_HEADERS vulkan/vk_layer.h NO_CMAKE_FIND_ROOT_PATH)
if(NOT VULKAN_HEADERS)
  message(FATAL_ERROR "Vulkan headers not found (apt install libvulkan-dev)")
endif()
set(S2Q_VK_INCLUDE ${CMAKE_BINARY_DIR}/vulkan-headers)
foreach(dir vulkan vk_video)
  if(EXISTS ${VULKAN_HEADERS}/${dir})
    file(COPY ${VULKAN_HEADERS}/${dir} DESTINATION ${S2Q_VK_INCLUDE})
  endif()
endforeach()

set(S2Q_LAYER_DIR ${CMAKE_BINARY_DIR}/layer)
add_library(VkLayer_s2q_capture SHARED src/layer.cpp)
target_include_directories(VkLayer_s2q_capture PRIVATE ${S2Q_VK_INCLUDE})
target_compile_definitions(VkLayer_s2q_capture PRIVATE VK_NO_PROTOTYPES)
target_link_libraries(VkLayer_s2q_capture PRIVATE s2q_bridge)
target_compile_options(VkLayer_s2q_capture PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
# Bundle the C++ runtime so the layer works with whatever libstdc++ the guest
# (or vrcompositor) brings, and export only the loader entry points.
target_link_options(VkLayer_s2q_capture PRIVATE
  -static-libstdc++ -static-libgcc
  -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/exports.map
  -Wl,--no-undefined)
set_target_properties(VkLayer_s2q_capture PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${S2Q_LAYER_DIR})
add_custom_command(TARGET VkLayer_s2q_capture POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/VkLayer_s2q_capture.json ${S2Q_LAYER_DIR}/)
install(DIRECTORY ${S2Q_LAYER_DIR}/ DESTINATION layer)

option(S2Q_LAYER_TESTS "Build the layer test (needs the Vulkan loader; runs on lavapipe)" ON)
if(S2Q_LAYER_TESTS AND NOT CMAKE_CROSSCOMPILING)
  find_package(Vulkan REQUIRED)
  add_executable(capture_test tests/capture_test.cpp)
  target_link_libraries(capture_test PRIVATE s2q_bridge Vulkan::Vulkan)
  add_dependencies(capture_test VkLayer_s2q_capture)

  # The test installs the layer as an implicit layer in a private
  # XDG_DATA_HOME, the way the guest session does.
  set(S2Q_TEST_XDG ${CMAKE_BINARY_DIR}/test-xdg)
  file(READ ${CMAKE_CURRENT_SOURCE_DIR}/VkLayer_s2q_capture.json S2Q_MANIFEST)
  string(REPLACE "./libVkLayer_s2q_capture.so" "${S2Q_LAYER_DIR}/libVkLayer_s2q_capture.so"
         S2Q_MANIFEST "${S2Q_MANIFEST}")
  file(WRITE ${S2Q_TEST_XDG}/vulkan/implicit_layer.d/VkLayer_s2q_capture.json "${S2Q_MANIFEST}")

  find_file(S2Q_LAVAPIPE_ICD NAMES lvp_icd.json lvp_icd.x86_64.json lvp_icd.aarch64.json
            PATHS /usr/share/vulkan/icd.d /usr/local/share/vulkan/icd.d NO_DEFAULT_PATH
            DOC "lavapipe's ICD manifest")
  if(NOT S2Q_LAVAPIPE_ICD)
    message(FATAL_ERROR "the layer test needs lavapipe (mesa-vulkan-drivers); or pass -DS2Q_LAYER_TESTS=OFF")
  endif()
  enable_testing()
  add_test(NAME capture_layer COMMAND capture_test)
  set_tests_properties(capture_layer PROPERTIES
    TIMEOUT 120
    ENVIRONMENT "XDG_DATA_HOME=${S2Q_TEST_XDG};VK_DRIVER_FILES=${S2Q_LAVAPIPE_ICD};VK_ICD_FILENAMES=${S2Q_LAVAPIPE_ICD};S2Q_CAPTURE=1")
endif()
