// belady_cache.h: our handle cache (version 3) as a block cache for RocksDB 9.11.2.
//
//   rocksdb::BlockBasedTableOptions table;
//   table.block_cache = belady::new_belady_cache({.capacity = 512 << 20});
//
// or, in any tool that creates its cache from a string, after register_belady_cache():
//
//   --cache_uri='belady://capacity=536870912;estimated_entry_charge=4096'
//
// Like HyperClockCache, it accepts only keys of 16 bytes, which is what the block cache uses.
// docs/decisions.md lists the parts of rocksdb::Cache that it doesn't support.
#pragma once

#include <rocksdb/advanced_cache.h>
#include <rocksdb/cache.h>

#include <cstddef>
#include <memory>

namespace belady {

struct BeladyCacheOptions {
    std::size_t capacity = 0;  // bytes
    // The average charge of an entry, for the size of the table. RocksDB's advice for
    // HyperClockCache applies: use the block size.
    std::size_t estimated_entry_charge = 4096;
    int num_shard_bits = -1;  // -1: as many as LRUCache would take
    bool strict_capacity_limit = false;
    // The same default as RocksDB's caches: what the cache itself needs counts as capacity.
    rocksdb::CacheMetadataChargePolicy metadata_charge_policy = rocksdb::kFullChargeCacheMetadata;
    bool print_stats = false;  // to stderr, when the cache is destroyed
};

std::shared_ptr<rocksdb::Cache> new_belady_cache(const BeladyCacheOptions& options);

// Makes Cache::CreateFromString understand belady:// addresses.
void register_belady_cache();

}  // namespace belady
