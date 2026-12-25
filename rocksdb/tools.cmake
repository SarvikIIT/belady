# tools.cmake: programs that need RocksDB's source, not only its library.
# Included if BELADY_ROCKSDB_SOURCE_BUILD is on. See bench/build_rocksdb.sh.
set(ROCKSDB_SOURCE ${PROJECT_SOURCE_DIR}/third_party/rocksdb-9.11.2)

# RocksDB's code, compiled with RocksDB's flags and without our warnings.
function(rocksdb_target name)
    target_include_directories(${name} PRIVATE ${ROCKSDB_SOURCE} ${ROCKSDB_SOURCE}/include)
    target_compile_definitions(${name} PRIVATE ROCKSDB_PLATFORM_POSIX ROCKSDB_LIB_IO_POSIX OS_LINUX)
    target_compile_options(${name} PRIVATE -fno-rtti -include cstdint)
endfunction()

# ---- db_bench with our cache: --cache_uri=belady://... ----
find_library(GFLAGS_LIBRARY gflags)
if(GFLAGS_LIBRARY)
    add_executable(db_bench rocksdb/db_bench.cpp
        ${ROCKSDB_SOURCE}/tools/db_bench_tool.cc
        ${ROCKSDB_SOURCE}/tools/simulated_hybrid_file_system.cc)
    rocksdb_target(db_bench)
    target_compile_definitions(db_bench PRIVATE GFLAGS=gflags)
    target_link_libraries(db_bench PRIVATE belady_rocksdb ${GFLAGS_LIBRARY})
else()
    message(STATUS "gflags not found: skipping db_bench")
endif()

# ---- RocksDB's tests for caches, with ours added to the list ----
# The patch goes to a copy, so that third_party/ stays as it was downloaded.
set(patched ${CMAKE_BINARY_DIR}/rocksdb_tests)
file(REMOVE_RECURSE ${patched})
file(MAKE_DIRECTORY ${patched}/cache ${patched}/test_util)
file(COPY ${ROCKSDB_SOURCE}/cache/cache_test.cc DESTINATION ${patched}/cache)
file(COPY ${ROCKSDB_SOURCE}/test_util/secondary_cache_test_util.h DESTINATION ${patched}/test_util)
execute_process(COMMAND patch -p1 -i ${PROJECT_SOURCE_DIR}/rocksdb/cache_test.patch
                WORKING_DIRECTORY ${patched} COMMAND_ERROR_IS_FATAL ANY OUTPUT_QUIET)
add_executable(rocksdb_cache_test
    ${patched}/cache/cache_test.cc
    ${ROCKSDB_SOURCE}/test_util/secondary_cache_test_util.cc
    ${ROCKSDB_SOURCE}/test_util/testharness.cc
    ${ROCKSDB_SOURCE}/third-party/gtest-1.8.1/fused-src/gtest/gtest-all.cc)
target_include_directories(rocksdb_cache_test BEFORE PRIVATE ${patched})
rocksdb_target(rocksdb_cache_test)
target_include_directories(rocksdb_cache_test SYSTEM PRIVATE
    ${ROCKSDB_SOURCE}/third-party/gtest-1.8.1/fused-src)
target_link_libraries(rocksdb_cache_test PRIVATE belady_rocksdb)
# /3 is our cache with the expectations for LRUCache, /4 with those for HyperClockCache. The excluded
# tests can't apply to it. docs/decisions.md says why, one by one.
add_test(NAME rocksdb_cache_test COMMAND rocksdb_cache_test --gtest_filter=-*UsageTest/3:*CacheTest.UsageTest/4:*HitAndMiss/4:*ExternalRefPinsEntries/3:*ExternalRefPinsEntries/4:*OverCapacity/3:*CacheUniqueSeeds/3:*CacheUniqueSeeds/4)
