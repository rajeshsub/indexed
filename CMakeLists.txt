cmake_minimum_required(VERSION 3.28)
project(indexed VERSION 0.7.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Linux-only (§3 of docs/../indexed-plan.md)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "indexed targets Linux only.")
endif()

# ---------- Sanitizers: the whole program, third-party code included ----------
# Set before FetchContent so absl and re2 are built with the same flags as our
# code. absl's hash tables change their layout under AddressSanitizer, so a
# mix of instrumented and uninstrumented code crashes inside absl.
option(ENABLE_ASAN "Enable AddressSanitizer" OFF)
if(ENABLE_ASAN)
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
endif()

# ---------- Hardening: also before FetchContent, so it covers third-party code ----------
include(cmake/Hardening.cmake)

# ---------- Third-party via FetchContent (docs/adr/0004) ----------
# NOTE: strict warnings are applied only to our own targets (cmake/CompilerWarnings.cmake),
# after FetchContent, so third-party code isn't held to -Werror.
include(FetchContent)

# Every dependency is pinned to a full commit, since a tag can be moved.
# tools/deps_inventory.py checks this and keeps osv-scanner-custom.json, the
# list CI's dependency scan reads, in step with the pins below.

# Several fetched third-party CMakeLists.txt files declare a cmake_minimum_required()
# below what CMake 4.x still accepts (e.g. utf8proc). Allow those old policies to still
# configure rather than hard-erroring; this only affects FetchContent'd sources, not ours.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        f8d7d77c06936315286eb55f8de22cd23c188571 # v1.14.0
)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

FetchContent_Declare(
    absl
    GIT_REPOSITORY https://github.com/abseil/abseil-cpp.git
    GIT_TAG        216a6bed75c9ec254ae0e5af537e5b9635b45191 # 20240722.2
    # Our own code includes abseil headers (storage/IndexPool.h); SYSTEM keeps
    # them out of our -Wpedantic -Werror, which they don't satisfy.
    SYSTEM
)
set(ABSL_PROPAGATE_CXX_STD ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(absl)

FetchContent_Declare(
    re2
    GIT_REPOSITORY https://github.com/google/re2.git
    GIT_TAG        2d866a3d0753f4f4fce93cccc6c59c4b052d7db4 # 2024-03-01
    # re2's install(EXPORT) fails when absl targets aren't exported; strip it.
    PATCH_COMMAND ${CMAKE_COMMAND} -P "${CMAKE_SOURCE_DIR}/cmake/patch_re2.cmake"
)
set(RE2_BUILD_TESTING OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(re2)

FetchContent_Declare(
    utf8proc
    GIT_REPOSITORY https://github.com/JuliaStrings/utf8proc.git
    GIT_TAG        34db3f7954e9298e89f42641ac78e0450f80a70d # v2.9.0
)
set(UTF8PROC_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(UTF8PROC_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(utf8proc)

# Off by default (extra FetchContent + compile cost not worth paying on every
# debug/test build); the dedicated CI job and manual perf investigation turn
# it on (docs/adr/0011-benchmark-tooling.md).
option(BUILD_BENCHMARKS "Build Google Benchmark-based performance benchmarks" OFF)
if(BUILD_BENCHMARKS)
    FetchContent_Declare(
        benchmark
        GIT_REPOSITORY https://github.com/google/benchmark.git
        GIT_TAG        192ef10025eb2c4cdd392bc502f0c852196baa48 # v1.9.5
    )
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(benchmark)
endif()

find_package(PkgConfig REQUIRED)
# Module is named "blkid" (not "libblkid") in this distro's blkid.pc.
pkg_check_modules(BLKID REQUIRED IMPORTED_TARGET blkid)

# ---------- Strict warnings for our own targets ----------
include(cmake/CompilerWarnings.cmake)

# ---------- Install layout ----------
# The root helper's installed path. The GUI looks for it there, and the polkit
# policy names it (docs/adr/0018).
include(GNUInstallDirs)
set(INDEXED_HELPER_PATH "${CMAKE_INSTALL_FULL_LIBEXECDIR}/indexed/indexed-helper")
# Folders made by install get 0755 whatever the builder's umask: a group-
# writable /usr/libexec/indexed would make the GUI refuse the helper.
set(CMAKE_INSTALL_DEFAULT_DIRECTORY_PERMISSIONS
    OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)

# ---------- Subdirectories ----------
enable_testing()
add_subdirectory(src/core)
add_subdirectory(src/ui)
add_subdirectory(src/helper)
add_subdirectory(tests)
if(BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()
include(cmake/Packaging.cmake)

# ---------- Optional documentation ----------
option(BUILD_DOCS "Build Doxygen documentation" OFF)
if(BUILD_DOCS)
    find_package(Doxygen)
    if(DOXYGEN_FOUND)
        doxygen_add_docs(docs ${CMAKE_SOURCE_DIR}/src COMMENT "Generate API docs")
    endif()
endif()
