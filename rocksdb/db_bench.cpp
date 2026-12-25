// db_bench.cpp: RocksDB's own benchmark tool, with our cache available as --cache_uri=belady://...
//
// db_bench creates its block cache from that flag through RocksDB's object registry. So registering
// our cache before it starts is enough, and RocksDB doesn't have to be patched.
#include <rocksdb/db_bench_tool.h>

#include "belady_cache.h"

int main(int argc, char** argv) {
    belady::register_belady_cache();
    return ROCKSDB_NAMESPACE::db_bench_tool(argc, argv);
}
