// harness.cpp: measures the throughput and the latency of one cache variant.
//
// Usage: harness --variant NAME --keys FILE [--option value]...     prints one CSV row
//        harness --header                                           prints the column names
//
// Every thread runs a read-through workload: get(key), and after a miss put(key, value). The keys
// come from a file made by gen_trace.py, so the measured loop generates no random numbers. All
// threads read the same array, each in its own order (see KeyWalk).
//
// One run has three phases on the same cache:
//   1. Warm-up: one pass over all keys, always with 8 threads. Then every variant starts measuring
//      with an equally full cache, whatever its speed and the number of threads under test.
//   2. Untimed: reads the clock only at the start and the end. Gives the throughput.
//   3. Timed: reads the clock before and after every request. Gives the latencies. A clock read
//      costs about as much as a cache hit, which is why the throughput comes from phase 2.
//
// This is a closed loop: a thread sends its next request when the previous one is done. While a
// thread is stuck, the requests that it would have sent meanwhile are never sent, so they don't
// show up as slow. The numbers say how long requests take, not how long users would wait at a fixed
// arrival rate ("coordinated omission", see docs/04-harness.md).
#include <pthread.h>
#include <sys/resource.h>

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "checked_value.h"
#include "hash.h"
#include "histogram.h"
#include "locks.h"
#include "s3fifo.h"
#include "sharded.h"
#include "timed_lock.h"
#include "variants.h"
#ifdef BELADY_HAVE_ROCKSDB
#include "rocksdb_adapter.h"
#endif

namespace {

using namespace belady;
using Clock = std::chrono::steady_clock;

constexpr int kWarmupThreads = 8;

// The order in which one thread goes through the shared key array: block by block, where each
// thread jumps between the blocks in its own fixed, scattered order.
//
// Simply giving each thread its own starting point isn't enough. Threads run at different speeds,
// so after a while one follows closely behind another and finds every key freshly cached. That
// raised the hit ratio of the fastest cache by 2 points at 96 threads.
class KeyWalk {
public:
    KeyWalk(const std::vector<std::uint64_t>& keys, std::size_t thread)
        : keys_(keys), blocks_(keys.size() / kBlock), next_jump_(thread << 32) {
        if (blocks_ == 0) throw std::invalid_argument("the key file is too short");
    }

    std::uint64_t next() {
        if (position_ % kBlock == 0) position_ = mix(next_jump_++) % blocks_ * kBlock;
        return keys_[position_++];
    }

private:
    static constexpr std::size_t kBlock = 4096;  // long enough that jumping costs nothing
    const std::vector<std::uint64_t>& keys_;
    std::size_t blocks_;
    std::uint64_t next_jump_;  // different for every thread
    std::size_t position_ = 0;
};

struct Options {
    std::string variant;
    std::string keys_file;
    std::string workload = "custom";  // only a label for the CSV
    std::size_t capacity = 1 << 18;
    std::size_t value_size = 64;
    std::size_t shards = 16;
    int threads = 1;
    bool pin = false;
    double seconds = 3;
    int rep = 0;  // only a label for the CSV
};

Options parse(int argc, char** argv) {
    std::map<std::string, std::string> given;
    for (int i = 1; i + 1 < argc; i += 2) given[argv[i]] = argv[i + 1];
    if (argc % 2 == 0) throw std::invalid_argument("every option needs a value");
    Options options;
    for (const auto& [name, value] : given) {
        if (name == "--variant")
            options.variant = value;
        else if (name == "--keys")
            options.keys_file = value;
        else if (name == "--workload")
            options.workload = value;
        else if (name == "--capacity")
            options.capacity = std::stoull(value);
        else if (name == "--value-size")
            options.value_size = std::stoull(value);
        else if (name == "--shards")
            options.shards = std::stoull(value);
        else if (name == "--threads")
            options.threads = std::stoi(value);
        else if (name == "--pin")
            options.pin = value == "1";
        else if (name == "--seconds")
            options.seconds = std::stod(value);
        else if (name == "--rep")
            options.rep = std::stoi(value);
        else
            throw std::invalid_argument("unknown option " + name);
    }
    if (options.value_size == 0 || options.value_size > 1024 || options.value_size % 8 != 0) {
        throw std::invalid_argument("the value size must be a multiple of 8, at most 1024");
    }
    if (options.threads < 1) throw std::invalid_argument("at least 1 thread is needed");
    return options;
}

std::vector<std::uint64_t> read_keys(const std::string& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) throw std::runtime_error("cannot open " + path);
    std::vector<std::uint64_t> keys(static_cast<std::size_t>(file.tellg()) / 8);
    file.seekg(0);
    file.read(reinterpret_cast<char*>(keys.data()), static_cast<std::streamsize>(keys.size() * 8));
    if (keys.empty() || !file) throw std::runtime_error("no keys in " + path);
    return keys;
}

std::unique_ptr<Cache> make_variant(const Options& options) {
    const auto [capacity, value_size, shards] =
        std::tuple(options.capacity, options.value_size, options.shards);
    // The same caches with measured locks, to explain the slow requests (timed_lock.h).
    if (options.variant == "s3-mutex-waits") {
        return std::make_unique<Sharded<S3Fifo, TimedLock<StdMutexLock>>>(capacity, value_size,
                                                                          shards);
    }
    if (options.variant == "s3-spin-waits") {
        return std::make_unique<Sharded<S3Fifo, TimedLock<SpinLock>>>(capacity, value_size, shards);
    }
    if (options.variant == "s3-ticket-waits") {
        return std::make_unique<Sharded<S3Fifo, TimedLock<TicketLock>>>(capacity, value_size,
                                                                        shards);
    }
#ifdef BELADY_HAVE_ROCKSDB
    if (auto cache = make_rocksdb_cache(options.variant, capacity, value_size, shards))
        return cache;
#endif
    if (options.variant.starts_with("rocksdb")) {
        throw std::runtime_error("this build has no " + options.variant + ": RocksDB is missing");
    }
    return make_cache(options.variant, capacity, value_size, shards);
}

// What the slowest requests spent their time on. Kept per histogram bucket, because which requests
// are among the slowest 0.1% is only known at the end.
struct SlowRequests {
    std::vector<std::uint64_t> total_ns = std::vector<std::uint64_t>(Histogram::kBuckets);
    std::vector<std::uint64_t> lock_wait_ns = std::vector<std::uint64_t>(Histogram::kBuckets);
};

struct Result {
    std::uint64_t requests = 0;
    std::uint64_t hits = 0;
    std::uint64_t skipped_inserts = 0;
    std::uint64_t wrong_values = 0;
    double requests_per_second = 0;
    std::uint64_t involuntary_switches = 0;  // the kernel took the CPU away
    std::uint64_t long_holds = 0;
    Histogram hit_latency;
    Histogram miss_latency;
    SlowRequests slow;

    void add(const Result& other) {
        requests += other.requests;
        hits += other.hits;
        skipped_inserts += other.skipped_inserts;
        wrong_values += other.wrong_values;
        requests_per_second += other.requests_per_second;
        involuntary_switches += other.involuntary_switches;
        long_holds += other.long_holds;
        hit_latency.merge(other.hit_latency);
        miss_latency.merge(other.miss_latency);
        for (std::size_t i = 0; i < Histogram::kBuckets; ++i) {
            slow.total_ns[i] += other.slow.total_ns[i];
            slow.lock_wait_ns[i] += other.slow.lock_wait_ns[i];
        }
    }
};

// One read-through request. Returns whether it was a hit.
bool request(Cache& cache, std::uint64_t key, std::span<std::uint64_t> value, Result& result) {
    const bool hit = cache.get(key, std::as_writable_bytes(value));
    if (hit) {
        ++result.hits;
        result.wrong_values += !is_value_of(key, value);
    } else {
        make_value(key, value);
        result.skipped_inserts += !cache.put(key, std::as_bytes(value));
    }
    ++result.requests;
    return hit;
}

void timed_request(Cache& cache, std::uint64_t key, std::span<std::uint64_t> value,
                   Result& result) {
    const std::uint64_t waited_before = my_lock_times.wait_ns;
    const auto start = Clock::now();
    const bool hit = request(cache, key, value, result);
    const auto ns = static_cast<std::uint64_t>((Clock::now() - start).count());
    (hit ? result.hit_latency : result.miss_latency).record(ns);
    // Always 0 for normal variants, so they skip the bookkeeping.
    if (const std::uint64_t waited = my_lock_times.wait_ns - waited_before; waited > 0) {
        result.slow.total_ns[Histogram::bucket_of(ns)] += ns;
        result.slow.lock_wait_ns[Histogram::bucket_of(ns)] += waited;
    }
}

// Round-robin over the virtual CPUs. Linux numbers hyperthread pairs as 0-1, 2-3 and so on here, so
// the first half of the threads takes the even numbers and each gets a core of its own.
void pin_to_cpu(int thread) {
    const int cpus = static_cast<int>(std::thread::hardware_concurrency());
    const int place = thread % cpus;
    const int cpu = place < cpus / 2 ? 2 * place : 2 * (place - cpus / 2) + 1;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof set, &set) != 0) {
        throw std::runtime_error("cannot pin a thread to CPU " + std::to_string(cpu));
    }
}

std::uint64_t involuntary_switches_so_far() {
    rusage usage;
    getrusage(RUSAGE_THREAD, &usage);
    return static_cast<std::uint64_t>(usage.ru_nivcsw);
}

void warm_up(Cache& cache, const std::vector<std::uint64_t>& keys, std::size_t value_size) {
    std::vector<std::jthread> threads;
    for (std::size_t t = 0; t < kWarmupThreads; ++t) {
        threads.emplace_back([&, t] {
            std::vector<std::uint64_t> value(value_size / 8);
            Result ignored;
            const std::size_t end = (t + 1) * keys.size() / kWarmupThreads;
            for (std::size_t i = t * keys.size() / kWarmupThreads; i < end; ++i) {
                request(cache, keys[i], value, ignored);
            }
        });
    }
}

Result measure(Cache& cache, const std::vector<std::uint64_t>& keys, const Options& options,
               bool timed) {
    const auto thread_count = static_cast<std::size_t>(options.threads);
    std::vector<Result> results(thread_count);
    std::atomic<bool> stop{false};
    std::barrier start_line(options.threads + 1);
    std::vector<std::jthread> threads;
    for (std::size_t t = 0; t < thread_count; ++t) {
        threads.emplace_back([&, t] {
            if (options.pin) pin_to_cpu(static_cast<int>(t));
            std::vector<std::uint64_t> value(options.value_size / 8);
            Result mine;  // on this thread's own stack and heap, so threads share no cache lines
            KeyWalk walk(keys, t);
            start_line.arrive_and_wait();
            const std::uint64_t switches_before = involuntary_switches_so_far();
            const std::uint64_t long_holds_before = my_lock_times.long_holds;
            const auto start = Clock::now();
            // relaxed: only says when to end. No data depends on it.
            while (!stop.load(std::memory_order_relaxed)) {
                if (timed) {
                    timed_request(cache, walk.next(), value, mine);
                } else {
                    request(cache, walk.next(), value, mine);
                }
            }
            const std::chrono::duration<double> elapsed = Clock::now() - start;
            mine.requests_per_second = static_cast<double>(mine.requests) / elapsed.count();
            mine.involuntary_switches = involuntary_switches_so_far() - switches_before;
            mine.long_holds = my_lock_times.long_holds - long_holds_before;
            results[t] = std::move(mine);
        });
    }
    start_line.arrive_and_wait();
    std::this_thread::sleep_for(std::chrono::duration<double>(options.seconds));
    stop.store(true, std::memory_order_relaxed);  // relaxed: see the load above
    threads.clear();                              // joins them, so `results` is complete

    Result total;
    for (const Result& result : results) total.add(result);
    return total;
}

// The median cost of reading the clock. It is part of every latency that we report.
std::uint64_t clock_overhead_ns() {
    Histogram histogram;
    for (int i = 0; i < 1'000'000; ++i) {
        const auto start = Clock::now();
        histogram.record(static_cast<std::uint64_t>((Clock::now() - start).count()));
    }
    return histogram.percentile(0.5);
}

// Of the time that the requests above `threshold_ns` took, the part spent waiting for a lock.
double lock_wait_share(const SlowRequests& slow, std::uint64_t threshold_ns) {
    double total = 0, waiting = 0;
    for (std::size_t i = Histogram::bucket_of(threshold_ns); i < Histogram::kBuckets; ++i) {
        total += static_cast<double>(slow.total_ns[i]);
        waiting += static_cast<double>(slow.lock_wait_ns[i]);
    }
    return total == 0 ? 0 : waiting / total;
}

constexpr const char* kHeader =
    "variant,workload,threads,pinned,rep,capacity,value_size,shards,seconds,mops,mops_timed,"
    "hit_ratio,misses,skipped_inserts,p50_ns,p99_ns,p999_ns,p9999_ns,max_ns,hit_p50_ns,hit_p99_ns,"
    "hit_p999_ns,hit_p9999_ns,involuntary_switches,clock_ns,slow_lock_wait_share,long_holds";

void print_row(const Options& o, const Result& untimed, const Result& timed) {
    Histogram all = timed.hit_latency;
    all.merge(timed.miss_latency);
    const Histogram& hit = timed.hit_latency;
    std::printf("%s,%s,%d,%d,%d,%zu,%zu,%zu,%g,", o.variant.c_str(), o.workload.c_str(), o.threads,
                o.pin, o.rep, o.capacity, o.value_size, o.shards, o.seconds);
    std::printf("%.3f,%.3f,%.6f,%lu,%lu,", untimed.requests_per_second / 1e6,
                timed.requests_per_second / 1e6,
                static_cast<double>(untimed.hits) / static_cast<double>(untimed.requests),
                untimed.requests - untimed.hits, untimed.skipped_inserts);
    std::printf("%lu,%lu,%lu,%lu,%lu,", all.percentile(0.5), all.percentile(0.99),
                all.percentile(0.999), all.percentile(0.9999), all.max());
    std::printf("%lu,%lu,%lu,%lu,", hit.percentile(0.5), hit.percentile(0.99),
                hit.percentile(0.999), hit.percentile(0.9999));
    std::printf("%lu,%lu,%.4f,%lu\n", timed.involuntary_switches, clock_overhead_ns(),
                lock_wait_share(timed.slow, all.percentile(0.999)), timed.long_holds);
}

}  // namespace

int main(int argc, char** argv) try {
    if (argc == 2 && std::string(argv[1]) == "--header") {
        std::puts(kHeader);
        return 0;
    }
    const Options options = parse(argc, argv);
    const std::vector<std::uint64_t> keys = read_keys(options.keys_file);
    const std::unique_ptr<Cache> cache = make_variant(options);
    warm_up(*cache, keys, options.value_size);
    const Result untimed = measure(*cache, keys, options, false);
    const Result timed = measure(*cache, keys, options, true);
    if (untimed.wrong_values + timed.wrong_values > 0) {
        throw std::runtime_error("the cache returned wrong values; the measurement is worthless");
    }
    print_row(options, untimed, timed);
} catch (const std::exception& error) {
    std::cerr << "harness: " << error.what() << "\n";
    return 1;
}
