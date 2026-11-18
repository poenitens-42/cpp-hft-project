#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "engine/types.hpp"

namespace hft {

// OrderId -> pool index. Open addressing, linear probing, fixed capacity.
//
// Why not std::unordered_map: it allocates a node on every insert and
// chases a pointer on every lookup. This table is one flat array sized
// at construction (power of two, at least 2x the max live orders, so the
// load factor never exceeds 0.5) and never allocates afterwards.
//
// Deletion uses backward shift instead of tombstones, so probe lengths
// don't degrade over a long session of adds and cancels.
//
// Hashing is Fibonacci (multiply by 2^64/phi, keep the top bits). ITCH
// order refs are close to sequential, and the multiply spreads them.
//
// Capacity is the caller's job: never insert more than max_entries keys.
// OrderBook guarantees this because the pool runs out first.
class OrderMap {
public:
    explicit OrderMap(uint32_t max_entries) {
        const std::size_t cap =
            std::bit_ceil(std::max<std::size_t>(16, std::size_t{max_entries} * 2));
        mask_  = cap - 1;
        shift_ = 64 - static_cast<unsigned>(std::countr_zero(cap));
        slots_ = std::make_unique<Slot[]>(cap);
    }

    OrderMap(const OrderMap&) = delete;
    OrderMap& operator=(const OrderMap&) = delete;

    uint32_t find(OrderId id) const noexcept {
        for (std::size_t i = home(id);; i = (i + 1) & mask_) {
            const Slot& s = slots_[i];
            if (s.val == kNil) return kNil;
            if (s.key == id) return s.val;
        }
    }

    // Returns false (and changes nothing) if id is already present.
    bool insert(OrderId id, uint32_t val) noexcept {
        for (std::size_t i = home(id);; i = (i + 1) & mask_) {
            Slot& s = slots_[i];
            if (s.val == kNil) {
                s.key = id;
                s.val = val;
                ++size_;
                return true;
            }
            if (s.key == id) return false;
        }
    }

    // Removes id and returns its value, or kNil if absent. One probe
    // sequence for lookup + delete, which is what cancel needs.
    uint32_t extract(OrderId id) noexcept {
        for (std::size_t i = home(id);; i = (i + 1) & mask_) {
            Slot& s = slots_[i];
            if (s.val == kNil) return kNil;
            if (s.key == id) {
                const uint32_t v = s.val;
                remove_at(i);
                return v;
            }
        }
    }

    bool erase(OrderId id) noexcept { return extract(id) != kNil; }

    std::size_t size() const noexcept     { return size_; }
    std::size_t capacity() const noexcept { return mask_ + 1; }

private:
    struct Slot {
        OrderId  key = 0;
        uint32_t val = kNil;   // kNil marks an empty slot
    };

    std::size_t home(OrderId id) const noexcept {
        return static_cast<std::size_t>((id * 0x9E3779B97F4A7C15ull) >> shift_);
    }

    // Backward-shift delete: walk the cluster after the hole and pull
    // back any entry whose home slot is at or before the hole, so every
    // remaining key is still reachable from its home without tombstones.
    void remove_at(std::size_t hole) noexcept {
        std::size_t j = hole;
        for (;;) {
            j = (j + 1) & mask_;
            if (slots_[j].val == kNil) break;
            const std::size_t k = home(slots_[j].key);
            // Entry at j may stay iff its home k lies cyclically in (hole, j].
            const bool stays = (hole <= j) ? (hole < k && k <= j)
                                           : (hole < k || k <= j);
            if (stays) continue;
            slots_[hole] = slots_[j];
            hole = j;
        }
        slots_[hole].val = kNil;
        --size_;
    }

    std::unique_ptr<Slot[]> slots_;
    std::size_t mask_  = 0;
    unsigned    shift_ = 0;
    std::size_t size_  = 0;
};

} // namespace hft
