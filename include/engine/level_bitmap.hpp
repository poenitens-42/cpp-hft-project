#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace hft {

// Two-level occupancy bitmap over price levels: bit i is set when level i
// has at least one resting order.
//
//   words_   : one bit per level            (65536 levels -> 1024 words, 8 KB)
//   summary_ : one bit per non-zero word    (1024 words  -> 16 words, 128 B)
//
// Finding the next non-empty level (what best-price rescan needs) is then
// a mask plus one count-zeros instruction (tzcnt/lzcnt) in the current
// word, and if that word is empty, the same trick on the summary. Worst
// case is a scan of 16 summary words instead of walking up to 65536
// levels one at a time, and the inner steps have no data-dependent
// branches per level.
template <std::size_t Bits>
class LevelBitmap {
    static_assert(std::has_single_bit(Bits) && Bits >= 4096,
                  "Bits must be a power of two >= 4096");
    static constexpr std::size_t kWords   = Bits / 64;
    static constexpr std::size_t kSummary = kWords / 64;

public:
    static constexpr int64_t kNone = -1;

    void set(std::size_t i) noexcept {
        const std::size_t w = i >> 6;
        words_[w] |= bit(i);
        summary_[w >> 6] |= bit(w);
    }

    void clear(std::size_t i) noexcept {
        const std::size_t w = i >> 6;
        words_[w] &= ~bit(i);
        if (words_[w] == 0) summary_[w >> 6] &= ~bit(w);
    }

    bool test(std::size_t i) const noexcept { return (words_[i >> 6] & bit(i)) != 0; }

    // Lowest set index >= i, or kNone.
    int64_t find_first_ge(int64_t i) const noexcept {
        if (i < 0) i = 0;
        if (i >= static_cast<int64_t>(Bits)) return kNone;
        const auto u = static_cast<std::size_t>(i);
        std::size_t w = u >> 6;
        const uint64_t m = words_[w] & (~0ull << (u & 63));
        if (m) return static_cast<int64_t>((w << 6) | std::countr_zero(m));

        // Next non-empty word strictly after w, via the summary.
        ++w;
        if (w >= kWords) return kNone;
        std::size_t s = w >> 6;
        uint64_t sm = summary_[s] & (~0ull << (w & 63));
        for (;;) {
            if (sm) {
                const std::size_t word = (s << 6) | std::countr_zero(sm);
                return static_cast<int64_t>((word << 6) | std::countr_zero(words_[word]));
            }
            if (++s >= kSummary) return kNone;
            sm = summary_[s];
        }
    }

    // Highest set index <= i, or kNone.
    int64_t find_last_le(int64_t i) const noexcept {
        if (i < 0) return kNone;
        if (i >= static_cast<int64_t>(Bits)) i = static_cast<int64_t>(Bits) - 1;
        const auto u = static_cast<std::size_t>(i);
        std::size_t w = u >> 6;
        const uint64_t m = words_[w] & low_mask_inclusive(u & 63);
        if (m) return static_cast<int64_t>((w << 6) | (63 - std::countl_zero(m)));

        // Previous non-empty word strictly before w, via the summary.
        if (w == 0) return kNone;
        --w;
        std::size_t s = w >> 6;
        uint64_t sm = summary_[s] & low_mask_inclusive(w & 63);
        for (;;) {
            if (sm) {
                const std::size_t word = (s << 6) | (63 - std::countl_zero(sm));
                return static_cast<int64_t>((word << 6) | (63 - std::countl_zero(words_[word])));
            }
            if (s == 0) return kNone;
            sm = summary_[--s];
        }
    }

private:
    static constexpr uint64_t bit(std::size_t i) noexcept { return 1ull << (i & 63); }
    // Bits 0..b set. (2 << 63) wraps to 0 for unsigned, so b == 63 gives ~0.
    static constexpr uint64_t low_mask_inclusive(std::size_t b) noexcept {
        return (2ull << b) - 1;
    }

    std::array<uint64_t, kWords>   words_{};
    std::array<uint64_t, kSummary> summary_{};
};

} // namespace hft
