// belady_min.h: Belady's MIN, the best hit ratio that any policy could reach on a trace.
//
// L. A. Belady, "A study of replacement algorithms for a virtual-storage computer" (1966): evict
// the entry whose next use lies furthest in the future. That needs to know the future, so it only
// works offline, on a recorded trace. It serves as the upper bound in the hit-ratio plot.
//
// Like the other caches here, it inserts every key it misses on.
#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace belady {

// Returns one flag per request: true for a hit.
inline std::vector<bool> belady_min(const std::vector<std::uint64_t>& trace, std::size_t capacity) {
    // Walk backwards to find, for each request, when the same key is requested next.
    const std::size_t never = trace.size();
    std::vector<std::size_t> next_use(trace.size());
    std::unordered_map<std::uint64_t, std::size_t> seen_at;
    for (std::size_t i = trace.size(); i-- > 0;) {
        const auto [position, is_last_use] = seen_at.try_emplace(trace[i], i);
        next_use[i] = is_last_use ? never : position->second;
        position->second = i;
    }

    // The cached keys, ordered by next use. The last one is the one to evict.
    std::set<std::pair<std::size_t, std::uint64_t>> cached;
    std::vector<bool> hits(trace.size());
    for (std::size_t i = 0; i < trace.size(); ++i) {
        // If trace[i] is cached, it is stored with its next use, and that is this request.
        hits[i] = cached.erase({i, trace[i]}) == 1;
        if (!hits[i] && cached.size() == capacity) cached.erase(std::prev(cached.end()));
        cached.emplace(next_use[i], trace[i]);
    }
    return hits;
}

}  // namespace belady
