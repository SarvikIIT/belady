// hitratio.cpp: replays a trace against one policy and reports the hits.
//
// Usage: hitratio POLICY TRACE CAPACITY...              prints one CSV row per capacity:
//                                                       policy,capacity,requests,hits,hit_ratio
//        hitratio --warm POLICY TRACE CAPACITY...       the same, but replays the trace twice and
//                                                       counts only the second pass
//        hitratio --sequence POLICY TRACE CAPACITY...   prints one line of h (hit) and m (miss)
//                                                       per capacity, for tests/exact_sequence.py
// POLICY is s3fifo, lru, min (Belady's offline optimum), or any concurrent variant from variants.h,
// which then runs with 1 shard and 1 thread.
// TRACE has one key per line, and '#' starts a comment. If its name ends in .bin, it consists of raw
// 64-bit integers instead.
//
// Every request is read-through: look the key up, and insert it after a miss.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "belady_min.h"
#include "lru.h"
#include "s3fifo.h"
#include "variants.h"

namespace {

std::vector<std::uint64_t> read_trace(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("cannot open " + path);
    std::vector<std::uint64_t> keys;
    if (path.ends_with(".bin")) {
        keys.resize(std::filesystem::file_size(path) / sizeof(std::uint64_t));
        file.read(reinterpret_cast<char*>(keys.data()),
                  static_cast<std::streamsize>(keys.size() * sizeof(std::uint64_t)));
        return keys;
    }
    for (std::string line; std::getline(file, line);) {
        line.resize(std::min(line.size(), line.find('#')));
        if (line.find_first_not_of(" \t\r") != std::string::npos) keys.push_back(std::stoull(line));
    }
    return keys;
}

constexpr std::size_t kValueSize = sizeof(std::uint64_t);

template <typename Policy>
std::vector<bool> replay(const std::vector<std::uint64_t>& trace, Policy&& cache) {
    std::uint64_t value = 0;
    std::vector<bool> hits(trace.size());
    for (std::size_t i = 0; i < trace.size(); ++i) {
        hits[i] = cache.get(trace[i], std::as_writable_bytes(std::span(&value, 1)));
        if (hits[i]) {
            // The value stored for a key is the key itself, so a mixed-up entry can't go unnoticed.
            if (value != trace[i]) throw std::logic_error("the cache returned another key's value");
        } else {
            value = trace[i];
            cache.put(trace[i], std::as_bytes(std::span(&value, 1)));
        }
    }
    return hits;
}

std::vector<bool> run(const std::string& policy, const std::vector<std::uint64_t>& trace,
                      std::size_t capacity) {
    if (policy == "s3fifo") return replay(trace, belady::S3Fifo(capacity, kValueSize));
    if (policy == "lru") return replay(trace, belady::Lru(capacity, kValueSize));
    if (policy == "min") return belady::belady_min(trace, capacity);
    return replay(trace, *belady::make_cache(policy, capacity, kValueSize, 1));
}

void print_result(const std::string& policy, std::size_t capacity, std::span<const char> outcome,
                  bool as_sequence) {
    if (as_sequence) {
        std::printf("%.*s\n", static_cast<int>(outcome.size()), outcome.data());
        return;
    }
    const auto hits = std::ranges::count(outcome, 'h');
    std::printf("%s,%zu,%zu,%td,%.6f\n", policy.c_str(), capacity, outcome.size(), hits,
                static_cast<double>(hits) / static_cast<double>(outcome.size()));
}

}  // namespace

int main(int argc, char** argv) try {
    std::vector<std::string> args(argv + 1, argv + argc);
    const std::string mode = !args.empty() && args[0].starts_with("--") ? args[0] : "";
    if (!mode.empty()) args.erase(args.begin());
    if (args.size() < 3 || (mode != "" && mode != "--warm" && mode != "--sequence")) {
        std::cerr
            << "usage: hitratio [--warm|--sequence] {s3fifo|lru|min|VARIANT} TRACE CAPACITY...\n";
        return 2;
    }
    std::vector<std::uint64_t> trace = read_trace(args[1]);
    if (trace.empty()) throw std::runtime_error("the trace is empty");
    const std::size_t warmup = mode == "--warm" ? trace.size() : 0;
    if (warmup > 0) {
        trace.reserve(2 * warmup);
        std::copy_n(trace.begin(), warmup, std::back_inserter(trace));
    }
    for (std::size_t i = 2; i < args.size(); ++i) {
        const std::size_t capacity = std::stoull(args[i]);
        const std::vector<bool> hits = run(args[0], trace, capacity);
        std::string outcome;
        for (std::size_t r = warmup; r < hits.size(); ++r) outcome += hits[r] ? 'h' : 'm';
        print_result(args[0], capacity, outcome, mode == "--sequence");
    }
} catch (const std::exception& error) {
    std::cerr << "hitratio: " << error.what() << "\n";
    return 1;
}
