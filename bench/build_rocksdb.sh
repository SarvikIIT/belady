#!/usr/bin/env bash
# build_rocksdb.sh: builds RocksDB 9.11.2 from source, optimized and without debug assertions.
#
# Ubuntu's package is compiled with assertions on, which slows RocksDB down. The published numbers
# would then be unfair to it. PORTABLE=1 means "any x86-64 CPU", the same target as our own code.
# Takes roughly 10 minutes. The result goes to third_party/, which git ignores.
# Afterwards: cmake --preset release -DBELADY_ROCKSDB_SOURCE_BUILD=ON
set -euo pipefail
cd "$(dirname "$0")/.."
version=9.11.2
mkdir -p third_party && cd third_party
if [ ! -d rocksdb-$version ]; then
    curl -sSL -o rocksdb-$version.tar.gz https://github.com/facebook/rocksdb/archive/refs/tags/v$version.tar.gz
    echo "0466a3c220464410687c45930f3fa944052229c894274fddb7d821397f2b8fba  rocksdb-$version.tar.gz" | sha256sum -c
    tar xzf rocksdb-$version.tar.gz
fi
# "-include cstdint": this version doesn't compile with GCC 15 without it.
cmake -G Ninja -S rocksdb-$version -B rocksdb-build -DCMAKE_BUILD_TYPE=Release -DPORTABLE=1 \
    -DCMAKE_CXX_FLAGS="-include cstdint" -DFAIL_ON_WARNINGS=OFF -DROCKSDB_BUILD_SHARED=OFF \
    -DWITH_GFLAGS=OFF -DWITH_TESTS=OFF -DWITH_ALL_TESTS=OFF -DWITH_BENCHMARK_TOOLS=OFF \
    -DWITH_CORE_TOOLS=OFF -DWITH_TOOLS=OFF -DWITH_TRACE_TOOLS=OFF -DWITH_LIBURING=OFF
nice cmake --build rocksdb-build --target rocksdb -j "${JOBS:-8}"
