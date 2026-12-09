cmake_minimum_required(VERSION 3.16)

# Out-of-process image plugin sandbox and its transfer benchmark.
#
#   ivplugin-host   executable   loads a plugin shared library and bridges the
#                                framed protocol from imageplugin/process.h
#   ivplugin-bench  executable   transfer-path benchmark, EXCLUDE_FROM_ALL
#
# The application-side half of the protocol (ImagePluginClient and the host.h
# implementation) is a separate, public repository: ivplugin-client. It also owns
# plugin_wire_ext.h, which this sandbox includes - one definition, both ends.
#
# Standalone build:
#   git submodule update --init --recursive
#   cmake -S . -B build -G "Visual Studio 17 2022" -A x64
#   cmake --build build --config Release
#
# ImageViewer consumes this repo as a submodule (ImageViewApp/plugins/
# ivplugin-host), keeps the target names, and points IVPLUGIN_SDK_DIR /
# IVPLUGIN_CLIENT_DIR at its own checkouts so nothing is cloned twice.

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

# A plain variable, not a cache entry: a consumer that already set it in its own
# scope keeps its path, and -DIVPLUGIN_SDK_DIR=... still works.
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

# Client repo: single definition of plugin_wire_ext.h, and the
# imageplugin_runtime library the benchmark links.
if(NOT DEFINED IVPLUGIN_CLIENT_DIR)
    set(IVPLUGIN_CLIENT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ivplugin-client)
endif()
if(NOT EXISTS "${IVPLUGIN_CLIENT_DIR}/include/plugin_wire_ext.h")
    message(FATAL_ERROR
        "ivplugin-client not found at ${IVPLUGIN_CLIENT_DIR}. Run "
        "'git submodule update --init --recursive' or pass "
        "-DIVPLUGIN_CLIENT_DIR=<path-to-ivplugin-client>.")
endif()

# ---- Sandbox executable ----------------------------------------------------
# The client spawns it by file name (ivplugin-host[.exe]) from the application
# directory, so neither the target nor the output name may change.
if(IVPLUGIN_BUILD_SANDBOX)
    add_executable(ivplugin-host sandbox/ivplugin_host.cpp)
    target_link_libraries(ivplugin-host PRIVATE ImagePluginSdk)
    target_include_directories(ivplugin-host PRIVATE
        ${IVPLUGIN_CLIENT_DIR}/include)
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
# Never part of a default build. It drives the real client, so it needs
# imageplugin_runtime - provided by a consumer when it already added the client.
if(IVPLUGIN_BUILD_BENCH)
    if(NOT TARGET imageplugin_runtime)
        add_subdirectory(${IVPLUGIN_CLIENT_DIR}
            ${CMAKE_CURRENT_BINARY_DIR}/ivplugin-client EXCLUDE_FROM_ALL)
    endif()
    add_executable(ivplugin-bench bench/ivplugin_bench.cpp)
    set_target_properties(ivplugin-bench PROPERTIES EXCLUDE_FROM_ALL TRUE)
    target_link_libraries(ivplugin-bench PRIVATE imageplugin_runtime)
endif()