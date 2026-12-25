# belady: a concurrent S3-FIFO cache.
# Build with the presets: cmake --preset debug|tsan|release, cmake --build --preset ..., ctest --preset ...
cmake_minimum_required(VERSION 3.25)
project(belady LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---- Third-party ----
# GoogleTest is pinned and built from source, so it gets the same sanitizer flags as our code.
include(FetchContent)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_Declare(googletest SYSTEM
    URL https://github.com/google/googletest/archive/refs/tags/v1.18.0.tar.gz)
FetchContent_MakeAvailable(googletest)

# Our own code is held to stricter warnings than the third-party code.
function(belady_target name)
    target_compile_options(${name} PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
    # GCC warns that ThreadSanitizer ignores atomic_thread_fence. We know: tests/litmus/ exists for
    # that reason.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(${name} PRIVATE -Wno-tsan)
    endif()
endfunction()

# ---- Library ----
add_library(belady STATIC
    src/handle_cache.cpp
    src/lru.cpp
    src/s3fifo.cpp
    src/v2_cache.cpp
    src/variants.cpp)
find_package(Threads REQUIRED)
target_link_libraries(belady PUBLIC Threads::Threads)
target_include_directories(belady PUBLIC include src)
belady_target(belady)

# ---- Tools ----
add_executable(hitratio tools/hitratio.cpp)
belady_target(hitratio)
target_link_libraries(hitratio PRIVATE belady)

# ---- RocksDB, only for comparison ----
# The preset "tsan" goes without it: the library isn't built for ThreadSanitizer, which would then
# report races that don't exist.
option(BELADY_ROCKSDB_SOURCE_BUILD "Use the RocksDB from bench/build_rocksdb.sh" OFF)
if(NOT CMAKE_CXX_FLAGS_DEBUG MATCHES "sanitize=thread")
    if(BELADY_ROCKSDB_SOURCE_BUILD)
        set(ROCKSDB_INCLUDE ${PROJECT_SOURCE_DIR}/third_party/rocksdb-9.11.2/include)
        set(ROCKSDB_LIBRARY ${PROJECT_SOURCE_DIR}/third_party/rocksdb-build/librocksdb.a)
    else()
        find_path(ROCKSDB_INCLUDE rocksdb/cache.h)
        find_library(ROCKSDB_LIBRARY rocksdb)
    endif()
endif()
if(ROCKSDB_INCLUDE AND ROCKSDB_LIBRARY)
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_INCLUDES ${ROCKSDB_INCLUDE})
    check_cxx_source_compiles("#include <rocksdb/cache.h>
        int main() { return sizeof(rocksdb::HyperClockCacheOptions) == 0; }" HAVE_HYPER_CLOCK_CACHE)
    add_library(rocksdb_adapter STATIC bench/rocksdb_adapter.cpp)
    belady_target(rocksdb_adapter)
    target_include_directories(rocksdb_adapter PUBLIC bench)
    target_include_directories(rocksdb_adapter SYSTEM PRIVATE ${ROCKSDB_INCLUDE})
    target_link_libraries(rocksdb_adapter PUBLIC belady PRIVATE ${ROCKSDB_LIBRARY})
    target_compile_definitions(rocksdb_adapter PUBLIC BELADY_HAVE_ROCKSDB)
    if(HAVE_HYPER_CLOCK_CACHE)
        target_compile_definitions(rocksdb_adapter PRIVATE BELADY_HAVE_HYPER_CLOCK_CACHE)
    else()
        message(STATUS "This RocksDB has no HyperClockCache: skipping rocksdb-hcc")
    endif()

    # Version 3 as a rocksdb::Cache. That interface changes with almost every release, so this needs
    # the version that it was written for.
    check_cxx_source_compiles("#include <rocksdb/version.h>
        static_assert(ROCKSDB_MAJOR == 9 && ROCKSDB_MINOR == 11);
        int main() {}" IS_ROCKSDB_9_11)
    if(IS_ROCKSDB_9_11)
        add_library(belady_rocksdb STATIC rocksdb/belady_cache.cpp)
        belady_target(belady_rocksdb)
        target_include_directories(belady_rocksdb PUBLIC rocksdb)
        target_include_directories(belady_rocksdb SYSTEM PUBLIC ${ROCKSDB_INCLUDE})
        target_link_libraries(belady_rocksdb PUBLIC belady ${ROCKSDB_LIBRARY})
        if(BELADY_ROCKSDB_SOURCE_BUILD)
            # RocksDB's release build has no type information, and we derive from one of its classes.
            target_compile_options(belady_rocksdb PRIVATE -fno-rtti)
        endif()
    else()
        message(STATUS "This RocksDB isn't 9.11: skipping rocksdb/")
    endif()
else()
    message(STATUS "Building without RocksDB: skipping rocksdb-lru, rocksdb-hcc and rocksdb/")
endif()
if(BELADY_ROCKSDB_SOURCE_BUILD AND TARGET belady_rocksdb)
    include(rocksdb/tools.cmake)  # db_bench and RocksDB's own cache tests
endif()

# ---- Benchmark ----
add_executable(harness bench/harness.cpp)
belady_target(harness)
target_link_libraries(harness PRIVATE belady)
if(TARGET rocksdb_adapter)
    target_link_libraries(harness PRIVATE rocksdb_adapter)
endif()

# ---- Tests ----
enable_testing()
include(GoogleTest)
add_executable(tests
    tests/concurrent_test.cpp
    tests/handle_cache_test.cpp
    tests/histogram_test.cpp
    tests/locks_test.cpp
    tests/policy_test.cpp
    tests/ring_test.cpp
    tests/slot_table_test.cpp)
belady_target(tests)
target_include_directories(tests PRIVATE bench tools)
target_link_libraries(tests PRIVATE belady GTest::gtest_main)
if(TARGET rocksdb_adapter)
    target_sources(tests PRIVATE tests/rocksdb_adapter_test.cpp)
    target_link_libraries(tests PRIVATE rocksdb_adapter)
endif()
if(TARGET belady_rocksdb)
    target_sources(tests PRIVATE tests/belady_cache_test.cpp)
    target_link_libraries(tests PRIVATE belady_rocksdb)
endif()
gtest_discover_tests(tests TEST_FILTER "-EveryLock*:Variants/*:*Stress*")
# These start 8 threads each, so ctest must not run several of them at once.
gtest_discover_tests(tests TEST_FILTER "EveryLock*:Variants/*:*Stress*" TEST_LIST threaded
    PROPERTIES PROCESSORS 8)

# The C++ caches against the Python references, one test per trace so that they run in parallel.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
function(exact_sequence_test name)
    add_test(NAME exact_sequence_${name}
             COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/tests/exact_sequence.py
                     $<TARGET_FILE:hitratio> ${ARGN})
endfunction()
exact_sequence_test(hand file hand.txt)
exact_sequence_test(main_exactly_full file main_exactly_full.txt)
foreach(alpha 0.6 0.8 0.99 1.2)
    exact_sequence_test(zipf_${alpha} zipf ${alpha})
endforeach()
exact_sequence_test(scanmix scanmix 0.99)

# docs/atomics.md must list every atomic operation in the code, with its line number.
add_test(NAME atomics_doc
         COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/tests/atomics_doc.py)

# The memory orders of the seqlock, checked with a model checker (Ubuntu package: herdtools7).
find_program(HERD7 herd7)
if(HERD7)
    add_test(NAME litmus COMMAND ${PROJECT_SOURCE_DIR}/tests/litmus/run.sh)
else()
    message(STATUS "herd7 not found: skipping the litmus tests")
endif()

# Optional local additions, not part of the repository.
include(${PROJECT_SOURCE_DIR}/local.cmake OPTIONAL)
