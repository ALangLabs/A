cmake_minimum_required(VERSION 3.20)
project(Alang VERSION 0.0.1 LANGUAGES CXX C)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/AOptions.cmake)
# Shared by cmake/aruntime.cmake (libaruntime.a) and
# src/astra/runtime/CMakeLists.txt (a_vm_runtime), so it must be resolved
# before either subdirectory is added.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/ARuntimeSanitizerFlags.cmake)
enable_testing()
# Keep `a` / `a-lsp` at the build root so tooling/build/build.sh, ./ac and
# `tests/integration/run_tests.sh build/a` work unchanged.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
# Modules in dependency order (each owns its CMakeLists.txt)
add_subdirectory(src/astra)
add_subdirectory(tools/lsp)
# Stage the A runtime (src/astra/runtime/*.c) into build/astralib as
# libaruntime.a; `a run`/`a build` link it and the run-cache fingerprints it —
# keep the staged runtime fresh whenever `a` is rebuilt so `--target a` builds
# cannot serve binaries linked against a stale runtime.
include(cmake/aruntime.cmake)
add_dependencies(a aruntime)
# Packaging
include(GNUInstallDirs)
install(TARGETS a RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS a-lsp RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY src/astra/frontend/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/a/compiler
  FILES_MATCHING PATTERN "*.hpp")
install(DIRECTORY src/astra/runtime/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/a/runtime
  FILES_MATCHING PATTERN "*.hpp")
# Runtime + stdlib payload: an installed `a` locates both relative to its own
# executable — <prefix>/astralib (bin/../astralib in findRuntime) and
# <prefix>/share/a/stdlib (bin/../share/a/stdlib in defaultStdlibRoot). Without
# these the installed compiler cannot build or run a single program.
if(EXISTS "${CMAKE_BINARY_DIR}/astralib/libaruntime.a")
  install(DIRECTORY "${CMAKE_BINARY_DIR}/astralib/"
          DESTINATION astralib)
endif()
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/stdlib/"
        DESTINATION share/a/stdlib
        PATTERN "_acache_" EXCLUDE)
add_subdirectory(tests)
