// variants.h: creates any of our caches by the name that the benchmarks and the tests use.
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "belady/cache.h"

namespace belady {

// lru-mutex, s3-mutex, s3-spin and s3-ticket: sharded.h. (lru-spin and lru-ticket are only tested.)
// v2 and v2-block: v2_cache.h, where put gives up if the shard is busy, or waits.
const std::vector<std::string>& variant_names();

// Throws std::invalid_argument if the name is unknown.
std::unique_ptr<Cache> make_cache(const std::string& name, std::size_t capacity,
                                  std::size_t value_size, std::size_t shards);

}  // namespace belady
