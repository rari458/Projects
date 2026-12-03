cmake_minimum_required(VERSION 3.25)
project(quant_hybrid_engine VERSION 0.1.0 LANGUAGES CXX)

option(QE_BUILD_TESTS "Build C++ unit tests (GoogleTest)" ON)
option(QE_BUILD_BENCHMARKS "Build standalone C++ benchmark apps" ON)
option(QE_BUILD_PYTHON "Build pybind11 Python extension (Phase 4)" OFF)

find_package(Threads REQUIRED)

# Strict warning interface applied only to project-owned targets.
add_library(qe_warnings INTERFACE)
target_compile_options(qe_warnings INTERFACE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wshadow
    -Werror
)

# Phase 1: Header-only IPC library
add_library(qe_ipc INTERFACE)
target_include_directories(qe_ipc INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/cpp/include>
)
target_compile_features(qe_ipc INTERFACE cxx_std_20)
target_link_libraries(qe_ipc INTERFACE Threads::Threads rt)

# Phase 2: Header-only Core LOB & Engine library
add_library(qe_core INTERFACE)
target_link_libraries(qe_core INTERFACE qe_ipc)

# Phase 2: Global operator new zero-allocation runtime guard (tests & harness only)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cpp/src/alloc_guard.cpp")
    add_library(qe_alloc_guard STATIC cpp/src/alloc_guard.cpp)
    target_link_libraries(qe_alloc_guard PUBLIC qe_core PRIVATE qe_warnings)
endif()

# Phase 1: Standalone IPC consumer benchmark (enabled once cpp/apps/qe_ipc_bench.cpp is populated)
if(QE_BUILD_BENCHMARKS)
    file(SIZE "${CMAKE_CURRENT_SOURCE_DIR}/cpp/apps/qe_ipc_bench.cpp" _bench_size)
    if(_bench_size GREATER 0)
        add_executable(qe_ipc_bench cpp/apps/qe_ipc_bench.cpp)
        target_link_libraries(qe_ipc_bench PRIVATE qe_ipc qe_warnings)
    endif()
    file(SIZE "${CMAKE_CURRENT_SOURCE_DIR}/cpp/apps/qe_valgrind_harness.cpp" _vg_size)
    if (_vg_size GREATER 0 AND TARGET qe_alloc_guard)
        add_executable(qe_valgrind_harness cpp/apps/qe_valgrind_harness.cpp)
        target_link_libraries(qe_valgrind_harness PRIVATE qe_core qe_alloc_guard qe_warnings)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cpp/apps/qe_engine_cli.cpp")
        add_executable(qe_engine_cli cpp/apps/qe_engine_cli.cpp)
        target_link_libraries(qe_engine_cli PRIVATE qe_core qe_warnings)
    endif()
endif()

# Unit tests via pinned GoogleTest (CMake 4.x compatible)
if(QE_BUILD_TESTS)
    include(CTest)
    include(FetchContent)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY  https://github.com/google/googletest.git
        GIT_TAG         v1.16.0
        GIT_SHALLOW     TRUE
    )
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)

    include(GoogleTest)

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cpp/tests/test_ipc_spsc.cpp")
        add_executable(test_ipc_spsc cpp/tests/test_ipc_spsc.cpp)
        target_link_libraries(test_ipc_spsc PRIVATE qe_ipc qe_warnings GTest::gtest_main)
        gtest_discover_tests(test_ipc_spsc)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cpp/tests/test_book_primitives.cpp")
        add_executable(test_book_primitives cpp/tests/test_book_primitives.cpp)
        target_link_libraries(test_book_primitives PRIVATE qe_core qe_alloc_guard qe_warnings GTest::gtest_main)
        gtest_discover_tests(test_book_primitives)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cpp/tests/test_order_book.cpp")
        add_executable(test_order_book cpp/tests/test_order_book.cpp)
        target_link_libraries(test_order_book PRIVATE qe_core qe_alloc_guard qe_warnings GTest::gtest_main)
        gtest_discover_tests(test_order_book)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cpp/tests/test_engine_streams.cpp")
        add_executable(test_engine_streams cpp/tests/test_engine_streams.cpp)
        target_link_libraries(test_engine_streams PRIVATE qe_core qe_alloc_guard qe_warnings GTest::gtest_main)
        gtest_discover_tests(test_engine_streams)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cpp/tests/test_matching_engine.cpp")
        add_executable(test_matching_engine cpp/tests/test_matching_engine.cpp)
        target_link_libraries(test_matching_engine PRIVATE qe_core qe_alloc_guard qe_warnings GTest::gtest_main)
        gtest_discover_tests(test_matching_engine)
    endif()
endif()

# Phase 4: Zero-copy pybind11 research interface (never link qe_alloc_guard)
if(QE_BUILD_PYTHON)
    find_package(Python 3.10 COMPONENTS Interpreter Development.Module REQUIRED)
    find_package(pybind11 CONFIG REQUIRED)

    pybind11_add_module(core_engine MODULE NO_EXTRAS cpp/bindings/py_core_engine.cpp)
    target_link_libraries(core_engine PRIVATE qe_core qe_warnings)
endif()
