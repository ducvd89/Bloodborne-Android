// bbport: the cost of CPU write-fault tracking (write faults on pages the buffer and texture caches
// protect, Rasterizer::OnWriteFault). Three switches, each on by default:
//   BB_FAULT_PREPARE=0     no range announcement before the HLE bulk writers (memcpy/memset/memmove):
//                          the writes fault page by page again.
//   BB_FAULT_DRAIN=always  a write fault on the GPU command thread always drains the draw pipe (the
//                          old behaviour); else only when a queued packet may read the pages.
//   BB_FAULT_SPINLOCK=1    the region/page locks spin without sleeping again (the old behaviour).
#pragma once

#include <atomic>
#include <ctime>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace BbFault {

inline bool Prepare() {
    static const bool on = [] {
        const char* env = std::getenv("BB_FAULT_PREPARE");
        return !(env && env[0] == '0');
    }();
    return on;
}
inline bool DrainAlways() {
    static const bool always = [] {
        const char* env = std::getenv("BB_FAULT_DRAIN");
        return env && std::strcmp(env, "always") == 0;
    }();
    return always;
}
inline bool SpinOnly() {
    static const bool spin = [] {
        const char* env = std::getenv("BB_FAULT_SPINLOCK");
        return env && env[0] == '1';
    }();
    return spin;
}

/// Logs the switches once (called when the page manager starts).
inline void LogSwitches() {
    static bool logged = false;
    if (logged) {
        return;
    }
    logged = true;
    std::printf("Write faults: range announce before HLE writes %s (BB_FAULT_PREPARE=0 off), draw pipe "
                "drain %s (BB_FAULT_DRAIN=always), region locks %s (BB_FAULT_SPINLOCK=1 spin)\n",
                Prepare() ? "on" : "off", DrainAlways() ? "always" : "only when queued draws may "
                "read the page",
                SpinOnly() ? "spinning" : "spin then sleep");
}

/// Counters (BB_FRAME_STATS output, driver.cpp).
/// A: announced ranges (calls that found protected pages), the protected pages in them (faults
/// avoided), ns spent announcing.
inline std::atomic<std::uint64_t> prepare_ranges{0}, prepare_pages{0}, prepare_ns{0};
/// B: write faults on the GPU command thread that drained the draw pipe, and that did not.
inline std::atomic<std::uint64_t> drains_done{0}, drains_skipped{0};
/// C: lock acquisitions that did not succeed at once, and their wait (ns), in all, and on the
/// write fault / announcement path.
inline std::atomic<std::uint64_t> lock_waits{0}, lock_wait_ns{0}, fault_lock_waits{0},
    fault_lock_wait_ns{0}, lock_sleeps{0};
/// bbport: the fault path's waits by lock (BB_FRAME_STATS "Fault path waits"): the page manager's
/// locks, the buffer cache's region locks, the texture cache's lock. Plus the fault invalidations
/// that skipped the texture cache (no tracked image on the pages, WatchedPages) and all of them.
enum LockKind : unsigned { KindOther, KindPageManager, KindBufferRegion, KindTextureCache, KindCount };
inline std::atomic<std::uint64_t> kind_waits[KindCount]{}, kind_wait_ns[KindCount]{};
inline std::atomic<std::uint64_t> texture_skips{0}, texture_checks{0};
/// bbport: how long the buffer cache's region locks are held, by holder: [0] the GPU side
/// (uploads, readbacks and state changes for draws), [1] the write fault path. Count, total,
/// holds over 1 ms, longest (BB_FRAME_STATS "Buffer region lock holds"). Off unless
/// BB_LOCK_HOLD_STATS=1: two clock reads per region lock (a diagnosis tool).
inline std::atomic<std::uint64_t> hold_count[2]{}, hold_ns[2]{}, hold_long[2]{}, hold_max_ns[2]{};
inline const bool hold_stats = [] {
    const char* env = std::getenv("BB_LOCK_HOLD_STATS");
    return env && env[0] == '1';
}();
struct HoldEntry {
    const void* mutex;
    std::uint64_t start;
};
inline constexpr unsigned HoldDepth = 16;
inline thread_local HoldEntry hold_stack[HoldDepth];
inline thread_local unsigned hold_depth = 0;
inline std::uint64_t MonotonicNs() { // async-signal-safe (the fault path runs in a signal handler)
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return std::uint64_t(ts.tv_sec) * 1000000000ull + std::uint64_t(ts.tv_nsec);
}
inline void NoteHoldAcquire(const void* mutex) {
    if (!hold_stats) {
        return;
    }
    if (hold_depth < HoldDepth) {
        hold_stack[hold_depth] = {mutex, MonotonicNs()};
    }
    ++hold_depth;
}
/// Set while this thread handles a write fault or announces a write.
inline thread_local bool in_fault_path = false;
struct FaultScope {
    bool previous = in_fault_path;
    FaultScope() {
        in_fault_path = true;
    }
    ~FaultScope() {
        in_fault_path = previous;
    }
};

inline void NoteHoldRelease(const void* mutex) {
    if (!hold_stats || hold_depth == 0) {
        return;
    }
    const unsigned stored = hold_depth < HoldDepth ? hold_depth : HoldDepth;
    for (unsigned i = stored; i-- > 0;) {
        if (hold_stack[i].mutex != mutex) {
            continue;
        }
        const std::uint64_t ns = MonotonicNs() - hold_stack[i].start;
        for (unsigned j = i + 1; j < stored; ++j) {
            hold_stack[j - 1] = hold_stack[j];
        }
        --hold_depth;
        const unsigned role = in_fault_path ? 1 : 0;
        hold_count[role].fetch_add(1, std::memory_order_relaxed);
        hold_ns[role].fetch_add(ns, std::memory_order_relaxed);
        if (ns > 1000000) {
            hold_long[role].fetch_add(1, std::memory_order_relaxed);
        }
        std::uint64_t max = hold_max_ns[role].load(std::memory_order_relaxed);
        while (ns > max &&
               !hold_max_ns[role].compare_exchange_weak(max, ns, std::memory_order_relaxed)) {
        }
        return;
    }
    --hold_depth; // taken while the stack was full: not timed
}

} // namespace BbFault

namespace Common {

inline void CpuPause() {
#if defined(__aarch64__)
    asm volatile("yield");
#elif defined(__x86_64__)
    asm volatile("pause");
#endif
}

/// A lock that spins briefly and then sleeps in the kernel (futex): the buffer cache's region locks
/// and the page manager's locks were spin locks, and a thread waiting for the recording thread's
/// upload (or for a preempted holder) burned a core in __aarch64_swp1_acq. Async-signal-safe:
/// write faults take it from the faulting thread's signal handler. BB_FAULT_SPINLOCK=1 spins
/// without end, as the spin lock did.
template <unsigned Kind = BbFault::KindOther>
class SleepMutexOf {
public:
    SleepMutexOf() = default;
    SleepMutexOf(const SleepMutexOf&) = delete;
    SleepMutexOf& operator=(const SleepMutexOf&) = delete;

    void lock() {
        std::uint32_t expected = 0;
        if (!state.compare_exchange_strong(expected, 1, std::memory_order_acquire,
                                           std::memory_order_relaxed)) [[unlikely]] {
            LockSlow();
        }
        if constexpr (Kind == BbFault::KindBufferRegion) {
            BbFault::NoteHoldAcquire(this);
        }
    }
    [[nodiscard]] bool try_lock() {
        std::uint32_t expected = 0;
        const bool locked = state.compare_exchange_strong(expected, 1, std::memory_order_acquire,
                                                          std::memory_order_relaxed);
        if constexpr (Kind == BbFault::KindBufferRegion) {
            if (locked) {
                BbFault::NoteHoldAcquire(this);
            }
        }
        return locked;
    }
    void unlock() {
        if constexpr (Kind == BbFault::KindBufferRegion) {
            BbFault::NoteHoldRelease(this);
        }
        if (state.exchange(0, std::memory_order_release) == 2) {
            syscall(SYS_futex, reinterpret_cast<std::uint32_t*>(&state), FUTEX_WAKE_PRIVATE, 1,
                    nullptr, nullptr, 0);
        }
    }

private:
    bool TrySpin(std::uint32_t iterations) {
        for (std::uint32_t i = 0; i < iterations; ++i) {
            std::uint32_t expected = 0;
            if (state.load(std::memory_order_relaxed) == 0 &&
                state.compare_exchange_weak(expected, 1, std::memory_order_acquire,
                                            std::memory_order_relaxed)) {
                return true;
            }
            CpuPause();
        }
        return false;
    }
    void NoteWait(std::chrono::steady_clock::time_point start) {
        const auto ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start)
                .count());
        BbFault::lock_waits.fetch_add(1, std::memory_order_relaxed);
        BbFault::lock_wait_ns.fetch_add(ns, std::memory_order_relaxed);
        if (BbFault::in_fault_path) {
            BbFault::fault_lock_waits.fetch_add(1, std::memory_order_relaxed);
            BbFault::fault_lock_wait_ns.fetch_add(ns, std::memory_order_relaxed);
            BbFault::kind_waits[Kind].fetch_add(1, std::memory_order_relaxed);
            BbFault::kind_wait_ns[Kind].fetch_add(ns, std::memory_order_relaxed);
        }
    }
    [[gnu::noinline]] void LockSlow() {
        const auto start = std::chrono::steady_clock::now();
        if (BbFault::SpinOnly()) {
            while (!TrySpin(1u << 16)) {
            }
            NoteWait(start);
            return;
        }
        // Region locks guard short sections: most waits end within a few hundred iterations.
        if (TrySpin(256)) {
            NoteWait(start);
            return;
        }
        // Drepper's futex mutex: 0 free, 1 locked, 2 locked with sleepers.
        for (;;) {
            if (state.exchange(2, std::memory_order_acquire) == 0) {
                break;
            }
            BbFault::lock_sleeps.fetch_add(1, std::memory_order_relaxed);
            syscall(SYS_futex, reinterpret_cast<std::uint32_t*>(&state), FUTEX_WAIT_PRIVATE, 2,
                    nullptr, nullptr, 0);
        }
        NoteWait(start);
    }

    std::atomic<std::uint32_t> state{0};
};
using SleepMutex = SleepMutexOf<>;
static_assert(sizeof(SleepMutex) == 4);

} // namespace Common
