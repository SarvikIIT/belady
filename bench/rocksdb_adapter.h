// rocksdb_adapter.h: RocksDB's block caches behind our Cache interface.
#pragma once

#include <cstddef>
#include <memory>
#include <string>

#include "belady/cache.h"

namespace belady {

// name is "rocksdb-lru" or "rocksdb-hcc". Returns null if this RocksDB version doesn't have it.
std::unique_ptr<Cache> make_rocksdb_cache(const std::string& name, std::size_t capacity,
                                          std::size_t value_size, std::size_t shards);

}  // namespace belady
