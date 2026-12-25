// checked_value.h: values that prove which key they belong to.
//
// Every word of the value depends on the key and on its own position. If a cache ever returns
// another key's value, or a value mixed from two writes, is_value_of notices. The tests check every
// hit this way, and so does the benchmark, so no benchmark number can come from a broken cache.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "hash.h"

namespace belady {

inline std::uint64_t checked_word(std::uint64_t key, std::size_t position) {
    return position == 0 ? key : mix(key + position);
}

inline void make_value(std::uint64_t key, std::span<std::uint64_t> value) {
    for (std::size_t i = 0; i < value.size(); ++i) value[i] = checked_word(key, i);
}

inline bool is_value_of(std::uint64_t key, std::span<const std::uint64_t> value) {
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] != checked_word(key, i)) return false;
    }
    return true;
}

}  // namespace belady
