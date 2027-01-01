// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: a set of register blocks that is walked by its words. std::bitset has no "next set bit" in
// libc++ (Bionic), and its |= goes bit by bit there: with 1664 blocks, walking and merging the dirty set
// a few times per draw took a fifth of the command thread's time on the Thor (sampled).
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

namespace AmdGpu {

template <std::size_t N>
class BlockSet {
public:
    [[nodiscard]] static constexpr std::size_t size() {
        return N;
    }
    void set(std::size_t i) {
        words[i / 64] |= std::uint64_t{1} << (i % 64);
    }
    [[nodiscard]] bool test(std::size_t i) const {
        return (words[i / 64] >> (i % 64)) & 1;
    }
    void reset() {
        words = {};
    }
    BlockSet& operator|=(const BlockSet& other) {
        for (std::size_t w = 0; w < words.size(); ++w) {
            words[w] |= other.words[w];
        }
        return *this;
    }
    [[nodiscard]] friend BlockSet operator|(BlockSet a, const BlockSet& b) {
        return a |= b;
    }
    bool operator==(const BlockSet&) const = default;
    /// fn(i) for every i in the set, in ascending order.
    template <typename Fn>
    void ForEach(Fn&& fn) const {
        for (std::size_t w = 0; w < words.size(); ++w) {
            for (std::uint64_t bits = words[w]; bits != 0; bits &= bits - 1) {
                fn(w * 64 + static_cast<std::size_t>(std::countr_zero(bits)));
            }
        }
    }

private:
    std::array<std::uint64_t, (N + 63) / 64> words{};
};

/// Bit w set: word w of two 32-word register blocks differs. Four words a compare on ARM: the compiler
/// left the plain loop scalar.
inline std::uint32_t DifferingWords(const std::uint32_t* a, const std::uint32_t* b) {
    std::uint32_t differ = 0;
#ifdef __aarch64__
    static constexpr std::uint32_t Weights[4] = {1, 2, 4, 8};
    const uint32x4_t weights = vld1q_u32(Weights);
    for (int w = 0; w < 32; w += 4) {
        const uint32x4_t same = vceqq_u32(vld1q_u32(a + w), vld1q_u32(b + w));
        differ |= vaddvq_u32(vbicq_u32(weights, same)) << w;
    }
#else
    for (int w = 0; w < 32; ++w) {
        differ |= std::uint32_t(a[w] != b[w]) << w;
    }
#endif
    return differ;
}

} // namespace AmdGpu
