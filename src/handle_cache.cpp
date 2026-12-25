// handle_cache.cpp: see handle_cache.h for the overview and handle_slot.h for the protocol.
//
// The policy is S3-FIFO as in s3fifo.cpp, with the same function names. With 1 shard, 1 thread and
// charges of 1 it gives the same hit or miss for every request (tests/exact_sequence.py).
#include "handle_cache.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <stdexcept>

namespace belady {

namespace {

// Memory per table slot and per entry the table may hold, for `charge_metadata`. An entry can have
// 2 places in each of the 2 queues (8 bytes each), one in the ghost queue, and a ghost's node in
// the hash map (about 40 bytes with the allocator's overhead).
constexpr std::size_t kBytesPerEntry = 4 * 8 + 8 + 40;

std::size_t metadata_bytes(std::size_t slots) {
    return slots * sizeof(HandleSlot) + slots / 2 * kBytesPerEntry;
}

// At most half of the slots are used, so searches are short.
std::size_t slots_for(std::size_t capacity, std::size_t estimated_charge, bool charge_metadata) {
    std::size_t per_entry = estimated_charge;
    if (charge_metadata) per_entry += metadata_bytes(2);
    const std::size_t entries = std::max<std::size_t>(capacity / per_entry, 1);
    std::size_t slots = std::bit_ceil(2 * entries);
    // Rounding up can double the table. For tiny charges, that could eat the whole capacity.
    while (charge_metadata && slots > 4 && metadata_bytes(slots) > capacity / 2) slots /= 2;
    return std::max<std::size_t>(slots, 4);
}

SlotState state_of(const HandleSlot& slot) {
    // relaxed: the callers hold the lock, and only the holder of the lock changes the state.
    return slot_word::state(slot.word.load(std::memory_order_relaxed));
}

std::uint64_t freq_of(const HandleSlot& slot) {
    // relaxed: only a hint for the policy.
    return slot_word::freq(slot.word.load(std::memory_order_relaxed));
}

}  // namespace

// ---- HandleCache: finds the shard, takes its lock, and destroys objects after releasing it ----

HandleCache::HandleCache(const HandleCacheOptions& options)
    : options_(options),
      shard_count_(options.shards),
      sharding_(options.shards, options.shards),  // only used for shard_of
      capacity_(options.capacity) {
    if (options.destroy == nullptr) throw std::invalid_argument("HandleCache: destroy is missing");
    if (options.estimated_charge == 0) throw std::invalid_argument("estimated_charge is 0");
    const std::size_t largest_share = share_of(options.capacity, 0);
    slots_per_shard_ = slots_for(largest_share, options.estimated_charge, options.charge_metadata);
    if (slots_per_shard_ > std::size_t{1} << kSlotBits) {
        throw std::invalid_argument("HandleCache: too many entries per shard. Use more shards");
    }
    slots_ = std::make_unique<HandleSlot[]>(slots_per_shard_ * shard_count_);
    const std::size_t metadata = options.charge_metadata ? metadata_bytes(slots_per_shard_) : 0;
    for (std::size_t i = 0; i < shard_count_; ++i) {
        shards_.emplace_back(&slots_[i * slots_per_shard_], slots_per_shard_,
                             share_of(options.capacity, i), metadata, options.strict_capacity);
    }
}

HandleCache::~HandleCache() {
    for (std::size_t i = 0; i < slot_count(); ++i) {
        const SlotState state = state_of(slots_[i]);
        if (state == SlotState::kVisible || state == SlotState::kErased) {
            options_.destroy(slots_[i].object, slots_[i].tag, options_.destroy_context);
        }
    }
}

HandleCache::Handle* HandleCache::lookup(const Key128& key) {
    // Uses nothing that inserts change except the slots themselves, so readers don't suffer from
    // writers in the same shard.
    const std::uint64_t hash = hash_of(key);
    HandleSlot* const table = &slots_[sharding_.shard_of(hash) * slots_per_shard_];
    std::size_t position = hash & (slots_per_shard_ - 1);
    for (std::size_t probes = 0; probes < slots_per_shard_; ++probes) {
        HandleSlot& slot = table[position];
        const RefResult result = try_ref(slot, key);
        if (result == RefResult::kHit) return &slot;
        if (result == RefResult::kWrongEntry) release(&slot);
        // relaxed: no entry was stored behind this slot, as far as we know. If one just has been,
        // we miss it, which a cache may do.
        if (slot.passed_by.load(std::memory_order_relaxed) == 0) return nullptr;
        position = (position + 1) & (slots_per_shard_ - 1);
    }
    return nullptr;
}

void HandleCache::ref(Handle* handle) {
    // relaxed: the caller holds a reference already, so the entry can't change, and whoever got
    // this handle from the caller synchronized with it. std::shared_ptr does the same.
    handle->word.fetch_add(slot_word::kOneRef, std::memory_order_relaxed);
}

bool HandleCache::release(Handle* handle, bool erase_if_last) {
    if (!erase_if_last && !drop_ref(*handle)) return false;  // nearly always
    DoomedList doomed;
    {
        Shard& shard = shard_of(*handle);
        const std::lock_guard guard(shard.lock_);
        if (erase_if_last) {
            shard.release_and_erase(*handle, doomed);
        } else {
            shard.free_erased(*handle, doomed);
        }
    }
    destroy(doomed);
    return !doomed.empty();
}

HandleCache::Inserted HandleCache::insert(const Key128& key, void* object, const void* tag,
                                          std::size_t charge, Handle** handle) {
    const std::uint64_t hash = hash_of(key);
    DoomedList doomed;
    Inserted result;
    {
        Shard& shard = shards_[sharding_.shard_of(hash)];
        const std::lock_guard guard(shard.lock_);
        result = shard.insert({key, object, tag, charge}, hash, handle, doomed);
    }
    destroy(doomed);
    if (result == Inserted::kDropped) options_.destroy(object, tag, options_.destroy_context);
    return result;
}

HandleCache::Handle* HandleCache::insert_standalone(const Key128& key, void* object,
                                                    const void* tag, std::size_t charge) {
    DoomedList doomed;
    Handle* handle = nullptr;
    {
        Shard& shard = shards_[sharding_.shard_of(hash_of(key))];
        const std::lock_guard guard(shard.lock_);
        while (!shard.fits(charge) && shard.evict(doomed)) {
        }
        if (charge == 0 || shard.fits(charge) || !shard.strict_) {
            handle = shard.make_standalone({key, object, tag, charge});
        }
    }
    destroy(doomed);
    return handle;
}

bool HandleCache::erase(const Key128& key) {
    const std::uint64_t hash = hash_of(key);
    DoomedList doomed;
    bool found = false;
    {
        Shard& shard = shards_[sharding_.shard_of(hash)];
        const std::lock_guard guard(shard.lock_);
        if (HandleSlot* slot = shard.find(key, hash)) {
            shard.retire(*slot, doomed);
            found = true;
        }
    }
    destroy(doomed);
    return found;
}

void HandleCache::erase_unreferenced() {
    for (Shard& shard : shards_) {
        DoomedList doomed;
        {
            const std::lock_guard guard(shard.lock_);
            for (std::size_t i = 0; i < slots_per_shard_; ++i) {
                HandleSlot& slot = shard.slots_[i];
                if (!try_claim(slot, SlotState::kVisible)) continue;
                shard.leave_queue(slot);
                shard.free_claimed(slot, doomed);
            }
        }
        destroy(doomed);
    }
}

void HandleCache::set_capacity(std::size_t capacity) {
    // relaxed: only for capacity(). The shards have their own copies, under their locks.
    capacity_.store(capacity, std::memory_order_relaxed);
    for (std::size_t i = 0; i < shard_count_; ++i) {
        Shard& shard = shards_[i];
        DoomedList doomed;
        {
            const std::lock_guard guard(shard.lock_);
            shard.set_capacity(share_of(capacity, i));
            while (!shard.fits(0) && shard.evict(doomed)) {
            }
        }
        destroy(doomed);
    }
}

void HandleCache::set_strict_capacity(bool strict) {
    for (Shard& shard : shards_) {
        const std::lock_guard guard(shard.lock_);
        shard.strict_ = strict;
    }
}

bool HandleCache::strict_capacity() const {
    const std::lock_guard guard(shards_.front().lock_);
    return shards_.front().strict_;
}

void HandleCache::for_each(const Visitor& visit) const {
    for (const Shard& shard : shards_) {
        const std::lock_guard guard(shard.lock_);
        for (std::size_t i = 0; i < slots_per_shard_; ++i) {
            const HandleSlot& slot = shard.slots_[i];
            if (state_of(slot) == SlotState::kVisible) {
                visit(slot.key(), slot.object, slot.tag, slot.charge);
            }
        }
    }
}

std::size_t HandleCache::capacity() const {
    // relaxed: a single number, and nothing else depends on it.
    return capacity_.load(std::memory_order_relaxed);
}

std::size_t HandleCache::usage() const {
    std::size_t total = 0;
    for (const Shard& shard : shards_) {
        const std::lock_guard guard(shard.lock_);
        total += shard.usage_ + shard.metadata_bytes_;
    }
    return total;
}

std::size_t HandleCache::pinned_usage() const {
    std::size_t total = 0;
    for (const Shard& shard : shards_) {
        const std::lock_guard guard(shard.lock_);
        total += shard.pinned_usage();
    }
    return total;
}

std::size_t HandleCache::entries() const {
    std::size_t total = 0;
    for (const Shard& shard : shards_) {
        const std::lock_guard guard(shard.lock_);
        total += shard.occupied_;
    }
    return total;
}

std::size_t HandleCache::total_passed_by() const {
    std::size_t total = 0;
    for (std::size_t i = 0; i < slot_count(); ++i) {
        // relaxed: only called when nobody else uses the cache.
        total += slots_[i].passed_by.load(std::memory_order_relaxed);
    }
    return total;
}

HandleCacheStats HandleCache::stats() const {
    HandleCacheStats total;
    for (const Shard& shard : shards_) {
        const std::lock_guard guard(shard.lock_);
        const HandleCacheStats& one = shard.stats_;
        total.inserts += one.inserts;
        total.evictions += one.evictions;
        total.table_full_evictions += one.table_full_evictions;
        total.standalone_inserts += one.standalone_inserts;
        total.dropped_inserts += one.dropped_inserts;
        total.stale_queue_entries += one.stale_queue_entries;
        total.pinned_skips += one.pinned_skips;
        total.queue_compactions += one.queue_compactions;
    }
    return total;
}

HandleCache::Shard& HandleCache::shard_of(const Handle& handle) {
    if (handle.standalone) return shards_[sharding_.shard_of(hash_of(handle.key()))];
    return shards_[static_cast<std::size_t>(&handle - slots_.get()) / slots_per_shard_];
}

void HandleCache::destroy(const DoomedList& doomed) const {
    for (const Doomed& one : doomed) {
        options_.destroy(one.object, one.tag, options_.destroy_context);
    }
}

std::size_t HandleCache::share_of(std::size_t capacity, std::size_t shard) const {
    return capacity / shard_count_ + (shard < capacity % shard_count_ ? 1 : 0);
}

// ---- One shard. From here on, the caller holds the lock. ----

HandleCache::Shard::Shard(HandleSlot* slots, std::size_t slot_count, std::size_t capacity,
                          std::size_t metadata_bytes, bool strict)
    : slots_(slots),
      slot_count_(slot_count),
      max_entries_(slot_count / 2),
      metadata_bytes_(metadata_bytes),
      strict_(strict),
      // Twice as long as needed for the live entries. See push().
      small_(2 * max_entries_),
      main_(2 * max_entries_),
      ghost_(max_entries_) {
    set_capacity(capacity);
}

void HandleCache::Shard::set_capacity(std::size_t capacity) {
    capacity_ = capacity - std::min(capacity, metadata_bytes_);
}

HandleCache::Inserted HandleCache::Shard::insert(NewEntry entry, std::uint64_t hash,
                                                 Handle** handle, DoomedList& doomed) {
    // The new version of an entry keeps its hits and its queue, but goes to the head of it. A
    // handle to the old version stays valid.
    HandleSlot* const old = find(entry.key, hash);
    if (old != nullptr) {
        entry.freq = freq_of(*old);
        entry.in_main = old->in_main;
        retire(*old, doomed);
    }
    make_room(entry.charge, doomed);

    const bool table_full = occupied_ >= max_entries_;
    if (handle == nullptr && (table_full || !fits(entry.charge))) {
        ++stats_.dropped_inserts;
        if (old != nullptr) ++stats_.evictions;  // its key is no longer cached
        return Inserted::kDropped;
    }
    if (!fits(entry.charge) && strict_) return Inserted::kRefused;
    if (table_full) {
        *handle = make_standalone(entry);
        return Inserted::kStandalone;
    }
    // Looked up after evicting, as in the pseudocode.
    if (old == nullptr) entry.in_main = ghost_charges_.contains(hash);
    HandleSlot* const slot = place(entry, hash, handle != nullptr ? 1 : 0);
    if (handle != nullptr) *handle = slot;
    if (old != nullptr) return Inserted::kReplaced;
    ++stats_.inserts;
    return Inserted::kCached;
}

bool HandleCache::Shard::fits(std::size_t charge) const {
    return usage_ + charge <= capacity_;
}

void HandleCache::Shard::make_room(std::size_t charge, DoomedList& doomed) {
    while (!fits(charge) || occupied_ >= max_entries_) {
        const bool only_the_table_is_full = fits(charge);
        if (!evict(doomed)) return;
        if (only_the_table_is_full) ++stats_.table_full_evictions;
    }
}

// Unlike in s3fifo.cpp, one queue may consist of entries that can't be evicted because they are in
// use. Then the other one has to help out.
bool HandleCache::Shard::evict(DoomedList& doomed) {
    if (10 * small_usage_ >= capacity_) {
        return evict_from_small(doomed) || evict_from_main(doomed);
    }
    return evict_from_main(doomed) || evict_from_small(doomed);
}

bool HandleCache::Shard::evict_from_small(DoomedList& doomed) {
    bool evicted = false;
    // Entries in use go back to the head, so this must end after one round.
    for (std::size_t left = small_.size(); left > 0; --left) {
        const std::uint64_t packed = small_.pop();
        HandleSlot* const slot = live_slot(packed);
        if (slot == nullptr) continue;
        if (freq_of(*slot) > 1) {
            small_usage_ -= slot->charge;
            main_usage_ += slot->charge;
            slot->in_main = true;
            push(main_, packed);
            if (10 * main_usage_ >= 9 * capacity_) evicted |= evict_from_main(doomed);
            continue;
        }
        if (!try_claim(*slot, SlotState::kVisible)) {
            ++stats_.pinned_skips;
            push(small_, packed);
            continue;
        }
        remember_in_ghost(hash_of(slot->key()), slot->charge);
        leave_queue(*slot);
        free_claimed(*slot, doomed);
        ++stats_.evictions;
        return true;
    }
    return evicted;
}

bool HandleCache::Shard::evict_from_main(DoomedList& doomed) {
    // After 3 rounds every freq would be 0 if readers didn't keep raising them. So the 4th round
    // takes the first entry that isn't in use, whatever its freq.
    // Upgrade path: if nearly everything is in use, this scans the whole queue for each insert.
    // HyperClockCache has a limit for that ("eviction_effort_cap").
    const std::size_t round = main_.size();
    for (std::size_t left = 4 * round; left > 0 && !main_.empty(); --left) {
        const std::uint64_t packed = main_.pop();
        HandleSlot* const slot = live_slot(packed);
        if (slot == nullptr) continue;
        const bool last_round = left <= round;
        if (freq_of(*slot) > 0 && !last_round) {
            // Can't go below 0: only the holder of the lock lowers freq.
            // relaxed: only a hint for the policy.
            slot->word.fetch_sub(slot_word::kOneFreq, std::memory_order_relaxed);
        } else if (try_claim(*slot, SlotState::kVisible)) {
            leave_queue(*slot);
            free_claimed(*slot, doomed);
            ++stats_.evictions;
            return true;
        } else {
            ++stats_.pinned_skips;
        }
        push(main_, packed);
    }
    return false;
}

// The slot that a queue entry stands for, or null if that entry has been erased or replaced.
HandleSlot* HandleCache::Shard::live_slot(std::uint64_t packed) {
    const QueueEntry entry = unpack(packed);
    if (slots_[entry.slot].generation == entry.generation) return &slots_[entry.slot];
    ++stats_.stale_queue_entries;
    return nullptr;
}

void HandleCache::Shard::push(Ring& queue, std::uint64_t packed) {
    // Stale entries can fill the queue up. Throwing them out takes time, but leaves it at most half
    // full, so it can't happen again before as many entries have been erased or replaced. So, per
    // erase, the cost is constant on average.
    if (queue.full()) {
        ++stats_.queue_compactions;
        for (std::size_t left = queue.size(); left > 0; --left) {
            const std::uint64_t old = queue.pop();
            if (live_slot(old) != nullptr) queue.push(old);
        }
    }
    queue.push(packed);
}

// As in the paper's size-aware version, G remembers entries whose charges add up to M's share.
void HandleCache::Shard::remember_in_ghost(std::uint64_t hash, std::size_t charge) {
    const std::size_t limit = 9 * capacity_ / 10;
    if (charge > limit) return;
    while (ghost_.full() || ghost_usage_ + charge > limit) {
        const auto oldest = ghost_charges_.find(ghost_.pop());
        ghost_usage_ -= oldest->second;
        ghost_charges_.erase(oldest);
    }
    // Already there: only possible if two keys have the same 64-bit hash.
    if (!ghost_charges_.emplace(hash, charge).second) return;
    ghost_.push(hash);
    ghost_usage_ += charge;
}

// ---- The table ----

HandleSlot* HandleCache::Shard::find(const Key128& key, std::uint64_t hash) {
    std::size_t position = hash & (slot_count_ - 1);
    for (std::size_t probes = 0; probes < slot_count_; ++probes, position = next(position)) {
        HandleSlot& slot = slots_[position];
        if (state_of(slot) == SlotState::kVisible && slot.key() == key) return &slot;
        // relaxed, here and in the next functions: only written under the lock.
        if (slot.passed_by.load(std::memory_order_relaxed) == 0) return nullptr;
    }
    return nullptr;
}

// Stores an entry and puts it into its queue. At most half of the slots are used, so there is one.
HandleSlot* HandleCache::Shard::place(const NewEntry& entry, std::uint64_t hash,
                                      std::uint64_t references) {
    std::size_t position = hash & (slot_count_ - 1);
    while (state_of(slots_[position]) != SlotState::kEmpty) {
        slots_[position].passed_by.fetch_add(1, std::memory_order_relaxed);
        position = next(position);
    }
    HandleSlot& slot = slots_[position];
    // relaxed, both: publish() puts them in order for the readers.
    slot.key_high.store(entry.key.high, std::memory_order_relaxed);
    slot.key_low.store(entry.key.low, std::memory_order_relaxed);
    slot.object = entry.object;
    slot.tag = entry.tag;
    slot.charge = entry.charge;
    slot.in_main = entry.in_main;
    slot.generation = next_generation_;
    next_generation_ = std::max<std::uint64_t>((next_generation_ + 1) & kGenerationMask, 1);

    ++occupied_;
    usage_ += entry.charge;
    (entry.in_main ? main_usage_ : small_usage_) += entry.charge;
    push(entry.in_main ? main_ : small_, pack({position, slot.generation}));
    publish(slot, entry.freq, references);
    return &slot;
}

// Takes an entry out of the cache. Returns true if it is gone, false if readers still hold it.
bool HandleCache::Shard::retire(HandleSlot& slot, DoomedList& doomed) {
    leave_queue(slot);
    // In this order. If we first saw that a reader holds the entry and then hid it, the reader
    // could leave in between. It would see an entry that isn't erased, we would see one in use,
    // and nobody would free it.
    hide(slot);
    return free_erased(slot, doomed);
}

// Its entry in the queue stays there, but no longer matches the generation.
void HandleCache::Shard::leave_queue(HandleSlot& slot) {
    (slot.in_main ? main_usage_ : small_usage_) -= slot.charge;
    slot.generation = 0;
}

bool HandleCache::Shard::free_erased(HandleSlot& slot, DoomedList& doomed) {
    if (slot.standalone) {
        // Only the last holder gets here, and no lookup can find it.
        // acquire: pairs with the release in drop_ref() of the other holders.
        slot.word.load(std::memory_order_acquire);
        doomed.push_back({slot.object, slot.tag});
        usage_ -= slot.charge;
        standalone_usage_ -= slot.charge;
        delete &slot;
        return true;
    }
    if (!try_claim(slot, SlotState::kErased)) return false;
    free_claimed(slot, doomed);
    return true;
}

void HandleCache::Shard::release_and_erase(HandleSlot& slot, DoomedList& doomed) {
    // Everything under the lock, so that the slot can't get a new entry in between.
    if (drop_ref(slot)) {
        free_erased(slot, doomed);
    } else if (!slot.standalone && try_claim(slot, SlotState::kVisible)) {
        leave_queue(slot);
        free_claimed(slot, doomed);
    }
}

// The slot is Busy, so it belongs to us. Makes it Empty.
void HandleCache::Shard::free_claimed(HandleSlot& slot, DoomedList& doomed) {
    doomed.push_back({slot.object, slot.tag});
    usage_ -= slot.charge;
    --occupied_;
    const std::size_t position = static_cast<std::size_t>(&slot - slots_);
    for (std::size_t i = hash_of(slot.key()) & (slot_count_ - 1); i != position; i = next(i)) {
        slots_[i].passed_by.fetch_sub(1, std::memory_order_relaxed);
    }
    // relaxed: readers read nothing from an Empty slot, and the next insert holds the lock.
    slot.word.store(0, std::memory_order_relaxed);
}

HandleSlot* HandleCache::Shard::make_standalone(const NewEntry& entry) {
    auto* const slot = new HandleSlot;
    // relaxed, all three: nobody else knows this slot yet.
    slot->key_high.store(entry.key.high, std::memory_order_relaxed);
    slot->key_low.store(entry.key.low, std::memory_order_relaxed);
    slot->word.store(slot_word::make(SlotState::kErased, 0, 1), std::memory_order_relaxed);
    slot->object = entry.object;
    slot->tag = entry.tag;
    slot->charge = entry.charge;
    slot->standalone = true;
    usage_ += entry.charge;
    standalone_usage_ += entry.charge;
    ++stats_.standalone_inserts;
    return slot;
}

std::size_t HandleCache::Shard::pinned_usage() const {
    std::size_t total = standalone_usage_;
    for (std::size_t i = 0; i < slot_count_; ++i) {
        // relaxed: an approximate answer is fine while others work with the cache.
        const std::uint64_t word = slots_[i].word.load(std::memory_order_relaxed);
        const SlotState state = slot_word::state(word);
        // An Empty slot may have stray counts, see try_ref().
        const bool holds_entry = state == SlotState::kVisible || state == SlotState::kErased;
        if (!holds_entry || slot_word::refs(word) == 0) continue;
        // Like HyperClockCache: a pinned entry pins its slot as well.
        total += slots_[i].charge + (metadata_bytes_ > 0 ? sizeof(HandleSlot) : 0);
    }
    return total;
}

}  // namespace belady
