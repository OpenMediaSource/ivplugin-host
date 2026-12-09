cmake_minimum_required(VERSION 3.16)

# Out-of-process image plugin host.
#
# Three things live here, and only these three:
#   imageplugin_runtime  static lib   client API (imageplugin/host.h impl) that
#                                     spawns the sandbox and speaks the wire
#                                     protocol to it
#   ivplugin-host        executable   the sandbox: loads a plugin shared library
#                                     and bridges the framed protocol
#   ivplugin-bench       executable   transfer-path benchmark, EXCLUDE_FROM_ALL
#
# Standalone build:
#   git submodule update --init --recursive
#   cmake -S . -B build -G "Visual Studio 17 2022" -A x64
#   cmake --build build --config Release
#
# ImageViewer consumes this repo as a submodule (ImageViewApp/plugins/
# ivplugin-host), keeps the target names, and points IVPLUGIN_SDK_DIR at its own
# image-plugin-sdk checkout so both repositories share one SDK copy.

project(ivplugin-host VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    # Static CRT keeps the sandbox a single self-contained exe; the consumer sets
    # the same value, and re-setting it here only matters for standalone builds.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    add_compile_options(/utf-8)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS
        _CRT_NONSTDC_NO_WARNINGS)
endif()

option(IVPLUGIN_BUILD_SANDBOX "Build the ivplugin-host sandbox executable" ON)
option(IVPLUGIN_BUILD_BENCH "Build the ivplugin-bench diagnostic tool" ON)

# Overridden by ImageViewer so the two trees never carry two header copies of the
# same ABI. A plain variable, not a cache entry: a consumer that already set it
# in its own scope keeps its path, and -DIVPLUGIN_SDK_DIR=... still works.
if(NOT DEFINED IVPLUGIN_SDK_DIR)
    set(IVPLUGIN_SDK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/image-plugin-sdk)
endif()

if(NOT EXISTS "${IVPLUGIN_SDK_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
        "image-plugin-sdk not found at ${IVPLUGIN_SDK_DIR}. Run "
        "'git submodule update --init --recursive' or pass "
        "-DIVPLUGIN_SDK_DIR=<path-to-image-plugin-sdk>.")
endif()
# A consumer that already added the SDK (ImageViewer) must not get a second
# add_subdirectory for the same target.
if(NOT TARGET ImagePluginSdk)
    add_subdirectory(${IVPLUGIN_SDK_DIR}
        ${CMAKE_CURRENT_BINARY_DIR}/image-plugin-sdk EXCLUDE_FROM_ALL)
endif()

# ---- Runtime library -------------------------------------------------------
# imageplugin_client.cpp is the app-facing API, imageplugin_host.cpp owns the
# sandbox process and the pipe plumbing. Logging goes through ivplugin_log.h:
# LOGI/LOGE resolve to the consumer's log.h when IVPLUGIN_USE_EXTERNAL_LOG is
# defined, otherwise to stderr.
add_library(imageplugin_runtime STATIC
    runtime/imageplugin_client.cpp
    runtime/imageplugin_host.cpp)
target_link_libraries(imageplugin_runtime PUBLIC ImagePluginSdk)
target_include_directories(imageplugin_runtime PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

# ---- Sandbox executable ----------------------------------------------------
# The client spawns it by file name (ivplugin-host[.exe]) from the application
# directory, so neither the target nor the output name may change.
if(IVPLUGIN_BUILD_SANDBOX)
    add_executable(ivplugin-host sandbox/ivplugin_host.cpp)
    target_link_libraries(ivplugin-host PRIVATE ImagePluginSdk)
    target_include_directories(ivplugin-host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if(UNIX)
        target_link_libraries(ivplugin-host PRIVATE ${CMAKE_DL_LIBS})
    endif()
    if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
        install(TARGETS ivplugin-host RUNTIME DESTINATION .)
    endif()
endif()

# ---- Transfer benchmark ----------------------------------------------------
# Diagnostic only: measures the host <-> sandbox transfer cost, which the GUI
# cannot show (a batch job folds pipe, copy and PCIe costs into one number).
# Never part of a default build.
if(IVPLUGIN_BUILD_BENCH)
    add_executable(ivplugin-bench bench/ivplugin_bench.cpp)
    set_target_properties(ivplugin-bench PROPERTIES EXCLUDE_FROM_ALL TRUE)
    target_link_libraries(ivplugin-bench PRIVATE imageplugin_runtime)
endif()