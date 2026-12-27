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

# The stand-in display: a DRM/KMS device for vrcompositor, which the guest
# preloads (LD_PRELOAD) into SteamVR. Only the libc functions it answers for
# are exported.
add_library(s2q_drm SHARED src/drm_hooks.c src/drm_device.cpp)
target_link_libraries(s2q_drm PRIVATE s2q_bridge ${CMAKE_DL_LIBS})
target_compile_options(s2q_drm PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
# _FORTIFY_SOURCE would turn the definitions of open, readlink, realpath...
# into its inline wrappers.
set_source_files_properties(src/drm_hooks.c PROPERTIES COMPILE_OPTIONS "-U_FORTIFY_SOURCE;-D_FORTIFY_SOURCE=0;-Wno-nonnull-compare")
find_package(Threads REQUIRED)
target_link_libraries(s2q_drm PRIVATE Threads::Threads)
target_link_options(s2q_drm PRIVATE
  -static-libstdc++ -static-libgcc
  -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/drm_exports.map
  -Wl,--no-undefined)
set_target_properties(s2q_drm PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${S2Q_LAYER_DIR})

# The crash reporter, preloaded into SteamVR next to the stand-in display:
# where a process crashed, in crash.log. Plain C, nothing exported, nothing
# needed beyond libc.
add_library(s2q_crash SHARED src/crash.c)
target_compile_options(s2q_crash PRIVATE -Wall -Wextra -fno-omit-frame-pointer)
target_link_options(s2q_crash PRIVATE
  -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/crash_exports.map
  -Wl,--no-undefined)
set_target_properties(s2q_crash PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${S2Q_LAYER_DIR})
# A program that crashes as it is told, for the crash reporter's tests here
# and under PRoot. Not built for the guest, so it is not packaged.
if(NOT CMAKE_CROSSCOMPILING)
  find_package(Threads REQUIRED)
  add_executable(s2q-crash-test tests/crash_test.c tests/crash_nounwind.c)
  set_source_files_properties(tests/crash_nounwind.c PROPERTIES
    COMPILE_OPTIONS "-fno-asynchronous-unwind-tables;-fno-unwind-tables")
  target_compile_options(s2q-crash-test PRIVATE -O0 -g -fno-omit-frame-pointer -Wall -Wextra)
  target_link_libraries(s2q-crash-test PRIVATE Threads::Threads)
  set_target_properties(s2q-crash-test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${S2Q_LAYER_DIR}/bin)
endif()

# What a program sees of the stand-in display, through the kernel's interface
# alone: the session's check of it in the guest, and the stand-in
# vrcompositor of the PRoot integration test.
add_executable(s2q-drm-probe src/drm_probe.c)
target_compile_options(s2q-drm-probe PRIVATE -Wall -Wextra)
set_target_properties(s2q-drm-probe PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${S2Q_LAYER_DIR}/bin)

# What the guest's Vulkan driver can do (a device, GPU work, memory shared
# between processes), which the session checks before SteamVR starts. It
# loads the guest's libvulkan.so.1 itself, so it links only the C library.
add_executable(s2q-vk-probe src/vk_probe.c)
target_compile_options(s2q-vk-probe PRIVATE -Wall -Wextra)
target_include_directories(s2q-vk-probe PRIVATE ${S2Q_VK_INCLUDE})
target_link_libraries(s2q-vk-probe PRIVATE ${CMAKE_DL_LIBS})
set_target_properties(s2q-vk-probe PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${S2Q_LAYER_DIR}/bin)

# What works in the guest (system calls, devices, files), which the session
# checks at each start. Static: it runs whatever the guest's C library is.
add_executable(s2q-env-check src/env_check.c)
target_compile_options(s2q-env-check PRIVATE -Wall -Wextra)
if(CMAKE_C_FLAGS MATCHES "sanitize")
  target_link_libraries(s2q-env-check PRIVATE Threads::Threads)  # a sanitizer can't link statically
else()
  target_link_options(s2q-env-check PRIVATE -static -pthread)
endif()
set_target_properties(s2q-env-check PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${S2Q_LAYER_DIR}/bin)

install(DIRECTORY ${S2Q_LAYER_DIR}/ DESTINATION layer USE_SOURCE_PERMISSIONS)

option(S2Q_LAYER_TESTS "Build the layer test (needs the Vulkan loader; runs on lavapipe)" ON)
if(S2Q_LAYER_TESTS AND NOT CMAKE_CROSSCOMPILING)
  find_package(Vulkan REQUIRED)
  add_executable(capture_test tests/capture_test.cpp)
  target_link_libraries(capture_test PRIVATE s2q_bridge Vulkan::Vulkan)
  add_dependencies(capture_test VkLayer_s2q_capture s2q_drm)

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

  # The stand-in display, through real libdrm (apt install libdrm-dev).
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(LIBDRM REQUIRED IMPORTED_TARGET libdrm)
  # Linked with the library, which then comes before libdrm and libc the way
  # LD_PRELOAD puts it; this one also runs under the sanitizers.
  add_executable(drm_test tests/drm_test.cpp)
  target_link_libraries(drm_test PRIVATE -Wl,--no-as-needed s2q_drm -Wl,--as-needed
                        s2q_bridge PkgConfig::LIBDRM ${CMAKE_DL_LIBS})
  add_test(NAME stand_in_display COMMAND drm_test)
  set_tests_properties(stand_in_display PROPERTIES TIMEOUT 60)
  # Without it, loaded with LD_PRELOAD as in the guest. A sanitizer's runtime
  # must come first, so that build skips this one.
  if(NOT CMAKE_CXX_FLAGS MATCHES "sanitize" AND NOT CMAKE_C_FLAGS MATCHES "sanitize")
    add_executable(drm_test_preload tests/drm_test.cpp)
    target_link_libraries(drm_test_preload PRIVATE s2q_bridge PkgConfig::LIBDRM ${CMAKE_DL_LIBS})
    add_dependencies(drm_test_preload s2q_drm)
    add_test(NAME stand_in_display_preload COMMAND drm_test_preload)
    set_tests_properties(stand_in_display_preload PROPERTIES
      TIMEOUT 60 ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:s2q_drm>")
    # The check the session runs in the guest, without a bridge: the
    # headset's display at its defaults.
    add_test(NAME stand_in_display_probe COMMAND s2q-drm-probe)
    set_tests_properties(stand_in_display_probe PROPERTIES TIMEOUT 30
      ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:s2q_drm>;S2Q_DRM_PROCESS=s2q-drm-probe;S2Q_BRIDGE_SOCKET=${CMAKE_BINARY_DIR}/no-bridge.sock"
      PASS_REGULAR_EXPRESSION "/dev/dri/card0: 226:0, msm 1\\.12\\.0; DSI-1 connected, 3360x1760 at 90\\.00 Hz; vblank every [0-9.]+ ms")
  endif()

  # The session's check of the GPU, on lavapipe.
  add_test(NAME vk_probe COMMAND s2q-vk-probe)
  set_tests_properties(vk_probe PROPERTIES TIMEOUT 60
    ENVIRONMENT "VK_DRIVER_FILES=${S2Q_LAVAPIPE_ICD};VK_ICD_FILENAMES=${S2Q_LAVAPIPE_ICD};XDG_DATA_HOME=${S2Q_TEST_XDG}"
    PASS_REGULAR_EXPRESSION "vulkan: llvmpipe.*: device ok, GPU work ok \\([0-9.]+ ms\\), shared memory ok")

  # What works on this machine, as the session asks in the guest.
  add_test(NAME env_check COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/env_check_test.sh $<TARGET_FILE:s2q-env-check>)
  set_tests_properties(env_check PROPERTIES TIMEOUT 60)

  # The crash reporter, preloaded into a program that crashes as it is told.
  # A sanitizer's runtime handles the signals itself, so that build skips it.
  if(NOT CMAKE_CXX_FLAGS MATCHES "sanitize" AND NOT CMAKE_C_FLAGS MATCHES "sanitize")
    add_dependencies(s2q-crash-test s2q_crash)
    add_test(NAME crash_reporter
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/crash_test.sh $<TARGET_FILE:s2q_crash> $<TARGET_FILE:s2q-crash-test>)
    set_tests_properties(crash_reporter PROPERTIES TIMEOUT 60)
  endif()

  # The headset swapchain's presentation engine on its own: present modes,
  # free images and present IDs.
  add_executable(present_timeline_test tests/present_timeline_test.cpp)
  target_include_directories(present_timeline_test PRIVATE src)
  target_link_libraries(present_timeline_test PRIVATE Threads::Threads)
  add_test(NAME present_timeline COMMAND present_timeline_test)
  set_tests_properties(present_timeline PROPERTIES TIMEOUT 30)

  add_test(NAME capture_layer COMMAND capture_test)
  set(S2Q_CAPTURE_ENV "XDG_DATA_HOME=${S2Q_TEST_XDG};VK_DRIVER_FILES=${S2Q_LAVAPIPE_ICD};VK_ICD_FILENAMES=${S2Q_LAVAPIPE_ICD};S2Q_CAPTURE=1")
  set_tests_properties(capture_layer PROPERTIES TIMEOUT 120 ENVIRONMENT "${S2Q_CAPTURE_ENV}")
  # Over a stand-in for Turnip on KGSL, which gives no GPU to an instance that
  # enabled VK_KHR_display: with the layer, the compositor's direct-mode
  # instance gets the GPU and the headset's display; without, nothing.
  add_library(s2q_test_kgsl_icd MODULE tests/kgsl_icd.c)
  target_include_directories(s2q_test_kgsl_icd PRIVATE ${Vulkan_INCLUDE_DIRS})
  set(S2Q_KGSL_ICD ${CMAKE_BINARY_DIR}/kgsl-icd/kgsl_icd.json)
  file(GENERATE OUTPUT ${S2Q_KGSL_ICD} CONTENT
       "{ \"file_format_version\": \"1.0.1\", \"ICD\": { \"library_path\": \"$<TARGET_FILE:s2q_test_kgsl_icd>\", \"api_version\": \"1.3.0\" } }\n")
  add_executable(kgsl_display_test tests/kgsl_display_test.c)
  target_link_libraries(kgsl_display_test PRIVATE Vulkan::Vulkan)
  add_dependencies(kgsl_display_test VkLayer_s2q_capture s2q_test_kgsl_icd)
  set(S2Q_KGSL_ENV "XDG_DATA_HOME=${S2Q_TEST_XDG};VK_DRIVER_FILES=${S2Q_KGSL_ICD};VK_ICD_FILENAMES=${S2Q_KGSL_ICD};S2Q_BRIDGE_SOCKET=${CMAKE_BINARY_DIR}/no-bridge.sock")
  add_test(NAME kgsl_display COMMAND kgsl_display_test with-layer)
  set_tests_properties(kgsl_display PROPERTIES TIMEOUT 60 ENVIRONMENT
    "${S2Q_KGSL_ENV};S2Q_CAPTURE=1;S2Q_CAPTURE_PROCESS=kgsl_display_test;S2Q_TEST_ICD_LOG=${CMAKE_BINARY_DIR}/kgsl-icd/with-layer.log")
  # Loaded where it isn't active, as in every Vulkan program of the session.
  add_test(NAME kgsl_display_elsewhere_on_kgsl COMMAND kgsl_display_test elsewhere-on-kgsl)
  set_tests_properties(kgsl_display_elsewhere_on_kgsl PROPERTIES TIMEOUT 60 ENVIRONMENT
    "${S2Q_KGSL_ENV};S2Q_CAPTURE=1;S2Q_CAPTURE_PROCESS=vrcompositor;S2Q_KGSL_DEVICE=${S2Q_KGSL_ICD};S2Q_TEST_ICD_LOG=${CMAKE_BINARY_DIR}/kgsl-icd/elsewhere-on-kgsl.log")
  add_test(NAME kgsl_display_elsewhere COMMAND kgsl_display_test elsewhere)
  set_tests_properties(kgsl_display_elsewhere PROPERTIES TIMEOUT 60 ENVIRONMENT
    "${S2Q_KGSL_ENV};S2Q_CAPTURE=1;S2Q_CAPTURE_PROCESS=vrcompositor;S2Q_KGSL_DEVICE=${CMAKE_BINARY_DIR}/kgsl-icd/no-such-device;S2Q_TEST_ICD_LOG=${CMAKE_BINARY_DIR}/kgsl-icd/elsewhere.log")
  # A device that asks for features the driver lacks.
  add_test(NAME kgsl_device_features COMMAND kgsl_display_test device)
  set_tests_properties(kgsl_device_features PROPERTIES TIMEOUT 60 ENVIRONMENT
    "${S2Q_KGSL_ENV};S2Q_CAPTURE=1;S2Q_CAPTURE_PROCESS=kgsl_display_test;S2Q_TEST_ICD_LOG=${CMAKE_BINARY_DIR}/kgsl-icd/device.log;S2Q_CAPTURE_LOG=${CMAKE_BINARY_DIR}/kgsl-icd/device-capture.log")
  add_test(NAME kgsl_display_without_layer COMMAND kgsl_display_test without-layer)
  set_tests_properties(kgsl_display_without_layer PROPERTIES TIMEOUT 60 ENVIRONMENT
    "${S2Q_KGSL_ENV};S2Q_TEST_ICD_LOG=${CMAKE_BINARY_DIR}/kgsl-icd/without-layer.log")

  # Again with the stand-in display preloaded, as in the guest: the layer and
  # a real Vulkan driver under its hooks, and the DRM nodes the layer reports.
  if(NOT CMAKE_CXX_FLAGS MATCHES "sanitize" AND NOT CMAKE_C_FLAGS MATCHES "sanitize")
    add_test(NAME capture_layer_stand_in COMMAND capture_test)
    set_tests_properties(capture_layer_stand_in PROPERTIES TIMEOUT 120
      ENVIRONMENT "${S2Q_CAPTURE_ENV};LD_PRELOAD=$<TARGET_FILE:s2q_drm>;S2Q_DRM_PROCESS=capture_test")
  endif()
endif()
