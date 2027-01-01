// SPDX-License-Identifier: GPL-2.0-or-later
// Faster paths of the renderer against what they replace: the register block set against std::bitset and
// the block compare against its plain loop (video_core/amdgpu/block_set.h), and the targeted wake of the draw pipe (vk_progress_event.h): every
// waiter must come back, with fewer wakes.
// c++ -std=c++20 -O2 -Igpu/shadps4 tests/test_cpu_paths.cpp -o /tmp/t && /tmp/t
#include <atomic>
#include <bitset>
#include <cassert>
#include <cstdio>
#include <random>
#include <thread>
#include <vector>

#include "video_core/amdgpu/block_set.h"
#include "video_core/renderer_vulkan/vk_progress_event.h"

namespace {
constexpr std::size_t N = 1664;

void Sets() {
    std::mt19937 random{1};
    for (int round = 0; round < 2000; ++round) {
        AmdGpu::BlockSet<N> a, b;
        std::bitset<N> ra, rb;
        const int count = random() % (round % 10 == 0 ? 3000 : 40);
        for (int i = 0; i < count; ++i) {
            const std::size_t x = i == 0 ? N - 1 : i == 1 ? 0 : random() % N;
            const std::size_t y = random() % N;
            a.set(x), ra.set(x), b.set(y), rb.set(y);
        }
        const auto check = [](const AmdGpu::BlockSet<N>& set, const std::bitset<N>& ref) {
            std::vector<std::size_t> walked, expected;
            set.ForEach([&](std::size_t i) { walked.push_back(i); });
            for (std::size_t i = 0; i < N; ++i) {
                assert(set.test(i) == ref.test(i));
                if (ref.test(i)) {
                    expected.push_back(i);
                }
            }
            assert(walked == expected);
        };
        check(a, ra);
        check(a | b, ra | rb);
        assert((a == b) == (ra == rb));
        a |= b, ra |= rb;
        check(a, ra);
        a.reset(), ra.reset();
        check(a, ra);
    }
}

/// BbWait::Event with std::atomic's wait instead of the futex.
struct Event {
    template <typename Done>
    void Wait(Done&& done) {
        while (!done()) {
            const std::uint32_t seen = seq.load(std::memory_order_acquire);
            waiters.fetch_add(1, std::memory_order_seq_cst);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (!done()) {
                seq.wait(seen);
            }
            waiters.fetch_sub(1, std::memory_order_release);
        }
    }
    void Notify() {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (waiters.load(std::memory_order_acquire) != 0) {
            ++wakes;
            seq.fetch_add(1, std::memory_order_release);
            seq.notify_all();
        }
    }
    std::atomic<std::uint32_t> seq{0}, waiters{0};
    std::atomic<std::uint64_t> wakes{0};
};

std::uint64_t Wakes(bool every) {
    using Progress = Vulkan::ProgressEvent<Event>;
    constexpr std::uint64_t Last = 200000;
    std::uint64_t total = 0;
    for (int round = 0; round < 10; ++round) {
        Progress progress{every};
        std::atomic<std::uint64_t> position{0}, packet{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&, t] {
                std::mt19937 random(round * 7 + t);
                for (std::uint64_t target = 0; target < Last;) {
                    target = std::min<std::uint64_t>(Last, target + 1 + random() % 997);
                    const auto counter = t & 1 ? Progress::Packet : Progress::Position;
                    const auto& value = t & 1 ? packet : position;
                    progress.Wait(counter, target,
                                  [&] { return value.load(std::memory_order_acquire) >= target; });
                }
            });
        }
        for (std::uint64_t i = 1; i <= Last; ++i) {
            packet.store(i, std::memory_order_release);
            position.store(i, std::memory_order_release);
            progress.Publish(i, i);
        }
        for (auto& thread : threads) {
            thread.join(); // a lost wake hangs here
        }
        total += progress.event.wakes.load();
    }
    return total;
}
} // namespace

void Words() {
    std::mt19937 random{2};
    for (int round = 0; round < 100000; ++round) {
        std::uint32_t a[32], b[32], expected = 0;
        for (int w = 0; w < 32; ++w) {
            a[w] = random();
            b[w] = random() % 8 ? a[w] : a[w] ^ (1u << (random() % 32));
            expected |= std::uint32_t(a[w] != b[w]) << w;
        }
        assert(AmdGpu::DifferingWords(a, b) == expected);
    }
}

int main() {
    Sets();
    Words();
    const std::uint64_t every = Wakes(true), targeted = Wakes(false);
    std::printf("cpu paths: ok (wakes: every publish %llu, targeted %llu)\n",
                (unsigned long long)every, (unsigned long long)targeted);
}
