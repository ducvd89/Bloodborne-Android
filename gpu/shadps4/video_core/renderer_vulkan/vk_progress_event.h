// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: wake a sleeping waiter only when the progress it waits for is there. The draw recording thread
// published its position after every packet and woke the command thread each time that one slept in a
// drain, which only looked and slept again: a system call a packet, a fifth of the recording thread's time
// on the Thor (sampled). A waiter now announces the position or packet it needs, and only a publish that
// reaches the lowest of these wakes (all of them; who is not done announces again).
// BB_DRAW_PIPE_WAKE=every: a wake at every publish, as before.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace Vulkan {

/// Event: BbWait::Event's Wait(done) and Notify().
template <typename Event>
class ProgressEvent {
public:
    enum Counter { Position, Packet, NumCounters };

    explicit ProgressEvent(bool every_publish_ = WakeEveryPublish()) : every_publish{every_publish_} {}

    static bool WakeEveryPublish() {
        const char* env = std::getenv("BB_DRAW_PIPE_WAKE");
        return env && std::strcmp(env, "every") == 0;
    }

    /// The publisher, after it stored its new progress (and only it).
    void Publish(std::uint64_t position, std::uint64_t packet) {
        if (!every_publish) {
            // Pairs with the fence in Wait: either this reads the waiter's target, or the waiter reads
            // the progress stored before.
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (position < wanted[Position].load(std::memory_order_acquire) &&
                packet < wanted[Packet].load(std::memory_order_acquire)) {
                return;
            }
            // Forgotten before the wake: whoever announced before this is woken by it.
            wanted[Position].exchange(None, std::memory_order_seq_cst);
            wanted[Packet].exchange(None, std::memory_order_seq_cst);
        }
        event.Notify();
    }

    /// Blocks until done(), which holds once `counter` reaches `target`.
    template <typename Done>
    void Wait(Counter counter, std::uint64_t target, Done&& done) {
        event.Wait([&] {
            if (done()) {
                return true;
            }
            std::uint64_t seen = wanted[counter].load(std::memory_order_relaxed);
            while (target < seen &&
                   !wanted[counter].compare_exchange_weak(seen, target, std::memory_order_seq_cst)) {
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);
            return done();
        });
    }

    Event event;

private:
    static constexpr std::uint64_t None = ~std::uint64_t{0};
    std::array<std::atomic<std::uint64_t>, NumCounters> wanted{None, None};
    bool every_publish;
};

} // namespace Vulkan
