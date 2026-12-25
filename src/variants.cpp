// variants.cpp: the list of our caches. See variants.h.
#include "variants.h"

#include <map>
#include <stdexcept>

#include "locks.h"
#include "lru.h"
#include "s3fifo.h"
#include "sharded.h"
#include "v2_cache.h"
#include "v3_cache.h"

namespace belady {

namespace {

using Factory = std::unique_ptr<Cache> (*)(std::size_t capacity, std::size_t value_size,
                                           std::size_t shards);

template <typename Policy, typename Lock>
std::unique_ptr<Cache> sharded(std::size_t capacity, std::size_t value_size, std::size_t shards) {
    return std::make_unique<Sharded<Policy, Lock>>(capacity, value_size, shards);
}

template <bool drop_when_busy>
std::unique_ptr<Cache> v2(std::size_t capacity, std::size_t value_size, std::size_t shards) {
    return std::make_unique<V2Cache>(capacity, value_size, shards, drop_when_busy);
}

std::unique_ptr<Cache> v3(std::size_t capacity, std::size_t value_size, std::size_t shards) {
    return std::make_unique<V3Cache>(capacity, value_size, shards);
}

const std::map<std::string, Factory>& factories() {
    static const std::map<std::string, Factory> all = {
        {"lru-mutex", sharded<Lru, StdMutexLock>},
        {"lru-spin", sharded<Lru, SpinLock>},
        {"lru-ticket", sharded<Lru, TicketLock>},
        {"s3-mutex", sharded<S3Fifo, StdMutexLock>},
        {"s3-spin", sharded<S3Fifo, SpinLock>},
        {"s3-ticket", sharded<S3Fifo, TicketLock>},
        {"v2", v2<true>},
        {"v2-block", v2<false>},
        {"v3", v3},
    };
    return all;
}

}  // namespace

const std::vector<std::string>& variant_names() {
    static const std::vector<std::string> names = [] {
        std::vector<std::string> all;
        for (const auto& [name, factory] : factories()) all.push_back(name);
        return all;
    }();
    return names;
}

std::unique_ptr<Cache> make_cache(const std::string& name, std::size_t capacity,
                                  std::size_t value_size, std::size_t shards) {
    const auto found = factories().find(name);
    if (found == factories().end()) throw std::invalid_argument("unknown cache variant " + name);
    return found->second(capacity, value_size, shards);
}

}  // namespace belady
