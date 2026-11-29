#pragma once

#include <cstdint>
#include <memory>
#include <stdexcept>

#include "engine/types.hpp"

namespace hft {

// One resting order, 32 bytes: two per cache line.
//
// prev/next are 32-bit pool indices, not pointers: half the size, and
// still valid if the pool is ever relocated or mapped into shared memory.
// While a node is free, `next` is reused as the free-list link.
struct OrderNode {
    OrderId  id;
    uint32_t prev;
    uint32_t next;
    Qty      qty;
    int32_t  level;   // index into the side's level array; price = base + level
    Side     side;
};
static_assert(sizeof(OrderNode) == 32, "OrderNode should stay 32 bytes");

// Fixed-capacity node pool with an intrusive LIFO free list.
//
// All memory is allocated and written once in the constructor, so the
// hot path never calls malloc and never takes a first-touch page fault.
// acquire()/release() are a couple of loads and stores each. LIFO reuse
// hands back the most recently freed node, which is likely still in cache.
class OrderPool {
public:
    explicit OrderPool(uint32_t capacity)
        : capacity_(checked(capacity)),
          nodes_(std::make_unique<OrderNode[]>(capacity)) {
        for (uint32_t i = 0; i + 1 < capacity_; ++i) nodes_[i].next = i + 1;
        nodes_[capacity_ - 1].next = kNil;
    }

    OrderPool(const OrderPool&) = delete;
    OrderPool& operator=(const OrderPool&) = delete;

    // Returns a free node index, or kNil if the pool is exhausted.
    uint32_t acquire() noexcept {
        const uint32_t i = free_head_;
        if (i != kNil) [[likely]] {
            free_head_ = nodes_[i].next;
            ++live_;
        }
        return i;
    }

    void release(uint32_t i) noexcept {
        nodes_[i].next = free_head_;
        free_head_ = i;
        --live_;
    }

    OrderNode&       operator[](uint32_t i) noexcept       { return nodes_[i]; }
    const OrderNode& operator[](uint32_t i) const noexcept { return nodes_[i]; }

    uint32_t live() const noexcept     { return live_; }
    uint32_t capacity() const noexcept { return capacity_; }

private:
    static uint32_t checked(uint32_t c) {
        if (c == 0 || c == kNil) throw std::invalid_argument("OrderPool: bad capacity");
        return c;
    }

    uint32_t capacity_;
    std::unique_ptr<OrderNode[]> nodes_;
    uint32_t free_head_ = 0;
    uint32_t live_ = 0;
};

} // namespace hft
