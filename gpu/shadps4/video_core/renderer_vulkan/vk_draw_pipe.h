// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: two-stage draw pipeline (docs/parallel_gpu.md, "Two-stage draw pipeline").
//
// The GPU command thread (stage A) decodes PM4, keeps the register file and selects pipelines;
// for a direct draw it writes a packet (the register blocks changed since the previous packet,
// the stages' user data, the draw parameters) into this ring and goes on decoding. The draw
// recording thread (stage B) owns the caches, the barriers and the command recording while
// packets are in flight: it applies each packet to its own copy of the registers and runs the
// rest of the draw. Anything else stage A does on that state waits for stage B to run dry
// (Drain) and then runs on stage A as before.

#pragma once

#include <cstdlib>
#include "bbport_place.h"
#include "bbport_threads.h"
#include "bbport_sections.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include "bbport_cpu.h"
#include "bbport_wait.h"

#include "common/assert.h"
#include "common/thread.h"
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_progress_event.h"

namespace Vulkan {

class DrawPipe {
public:
    /// Runs a packet on stage B.
    using Handler = void (*)(void* context, const u8* packet, u32 size);

    DrawPipe(Handler handler_, void* context_) : handler{handler_}, context{context_} {
        ring = std::make_unique<u8[]>(Capacity);
        thread = std::jthread([this](std::stop_token stop) { Run(stop); });
    }

    ~DrawPipe() {
        Drain();
        thread.request_stop();
        published.fetch_add(0, std::memory_order_seq_cst);
        wake.fetch_add(1, std::memory_order_seq_cst);
        wake.notify_one();
    }

    /// bbport: called on stage B after it ran a packet and found the ring empty, before it
    /// publishes the packet as consumed (stage A may use the scheduler right after that): the
    /// last point where stage B may release what it holds back while it has no more work
    /// (Scheduler::ReleaseHeldSignals).
    using IdleHook = void (*)(void* context);
    void SetIdleHook(IdleHook hook, void* hook_context) {
        idle_context = hook_context;
        idle_hook.store(hook, std::memory_order_release);
    }

    /// True on the draw recording thread.
    [[nodiscard]] static bool OnStageB() noexcept {
        return on_stage_b;
    }

    [[nodiscard]] u32 StageBThreadId() const noexcept {
        return stage_b_tid.load(std::memory_order_acquire);
    }

    /// Stage A: space for a packet of `size` bytes (8-byte aligned), valid until Commit().
    u8* Begin(u32 size) {
        size = Align(size + sizeof(Header));
        ASSERT(size <= Capacity / 4);
        u64 at = head;
        const u64 offset = at % Capacity;
        if (offset + size > Capacity) {
            // Wrap: the rest of the ring is skipped (a header with zero size marks it).
            WaitForSpace(at, Capacity - offset);
            reinterpret_cast<Header*>(ring.get() + offset)->size = 0;
            at += Capacity - offset;
            head = at;
            published.store(at, std::memory_order_release);
        }
        WaitForSpace(at, size);
        pending_size = size;
        auto* header = reinterpret_cast<Header*>(ring.get() + at % Capacity);
        header->size = size;
        return reinterpret_cast<u8*>(header + 1);
    }

    /// Stage A: hands the packet from Begin() to stage B.
    void Commit(u32 payload_size) {
        reinterpret_cast<Header*>(ring.get() + head % Capacity)->payload = payload_size;
        head += pending_size;
        published.store(head, std::memory_order_seq_cst);
        ++packets;
        if (sleeping.load(std::memory_order_seq_cst)) {
            wake.fetch_add(1, std::memory_order_seq_cst);
            wake.notify_one();
        }
    }

    /// Why stage A drained (statistics): a PM4 opcode, or one of these.
    enum Reason : u32 {
        ReasonConstRam = 256,
        ReasonCommands,
        ReasonCompute,
        ReasonSubmissionEnd,
        ReasonDraw,
        ReasonRasterizer,
        NumReasons,
    };
    std::array<u64, NumReasons> drains_by_reason{};
    std::array<u64, NumReasons> cycles_by_reason{};

    /// Stage A: waits until stage B has run every committed packet.
    void Drain(u32 reason = ReasonRasterizer) {
        if (consumed.load(std::memory_order_acquire) == head) {
            return;
        }
        ++drains;
        const u32 slot = reason < NumReasons ? reason : ReasonRasterizer;
        ++drains_by_reason[slot];
        const u64 start = BbCpu::Cycles();
        if (BbWait::Spinning()) {
            for (u32 spins = 0; consumed.load(std::memory_order_acquire) != head; ++spins) {
                if (spins < 4096) {
                    BbCpu::Pause();
                } else {
                    std::this_thread::yield();
                }
            }
        } else {
            // bbport: spin briefly, then sleep until stage B publishes `consumed`.
            SleepUntil(Progress::Position, head, [this] {
                return consumed.load(std::memory_order_acquire) == head;
            });
        }
        const u64 waited = BbCpu::Cycles() - start;
        drain_cycles += waited;
        cycles_by_reason[slot] += waited;
    }

    /// Stage A: the number the next committed packet gets (packets are numbered from 1), and
    /// whether stage B has run the packet with that number.
    [[nodiscard]] u64 NextPacket() const noexcept {
        return packets + 1;
    }
    /// Stage B: the number (NextPacket's) of the packet it is running.
    [[nodiscard]] u64 RunningPacket() const noexcept {
        return consumed_packets.load(std::memory_order_acquire) + 1;
    }
    [[nodiscard]] bool ReachedPacket(u64 number) const noexcept {
        return consumed_packets.load(std::memory_order_acquire) >= number;
    }
    /// Stage A: waits until stage B has run the packet `number` (Drain: all of them).
    void WaitForPacket(u64 number, u32 reason) {
        if (ReachedPacket(number)) {
            return;
        }
        ++drains;
        const u32 slot = reason < NumReasons ? reason : ReasonRasterizer;
        ++drains_by_reason[slot];
        const u64 start = BbCpu::Cycles();
        if (BbWait::Spinning()) {
            for (u32 spins = 0; !ReachedPacket(number); ++spins) {
                if (spins < 4096) {
                    BbCpu::Pause();
                } else {
                    std::this_thread::yield();
                }
            }
        } else {
            // consumed_packets advances before `consumed`, whose store notifies.
            SleepUntil(Progress::Packet, number, [this, number] { return ReachedPacket(number); });
        }
        const u64 waited = BbCpu::Cycles() - start;
        drain_cycles += waited;
        cycles_by_reason[slot] += waited;
    }

    /// Stage A: position after the last committed packet; Reached(position) once B ran it.
    [[nodiscard]] u64 Head() const noexcept {
        return head;
    }
    [[nodiscard]] bool Reached(u64 position) const noexcept {
        return consumed.load(std::memory_order_acquire) >= position;
    }

    [[nodiscard]] bool Idle() const noexcept {
        return consumed.load(std::memory_order_acquire) == head;
    }
    /// Stage B: the position of the packet it runs (packets before it have run).
    [[nodiscard]] u64 Consumed() const noexcept {
        return consumed.load(std::memory_order_acquire);
    }
    /// Stage B: bytes of packets committed and not run yet (the work queued for this thread).
    [[nodiscard]] u64 Backlog() const noexcept {
        return published.load(std::memory_order_acquire) - consumed.load(std::memory_order_relaxed);
    }

    /// Statistics (stage A): packets, drains that had to wait, cycles waited, cycles stage B
    /// spent running packets.
    u64 packets = 0, drains = 0, drain_cycles = 0;
    std::atomic<u64> busy_cycles{0};

private:
    struct Header {
        u32 size;    ///< bytes to the next packet (0: wrap to the ring start)
        u32 payload; ///< bytes written by the producer
    };
    static constexpr u64 Capacity = 16ull << 20;

    static constexpr u32 Align(u32 size) {
        return (size + 63) & ~63u;
    }

    using Progress = ProgressEvent<BbWait::Event>;

    /// Stage A: spins, then sleeps until done(), which holds once `counter` reaches `target`.
    template <typename Done>
    void SleepUntil(Progress::Counter counter, u64 target, Done&& done) {
        if (!BbWait::SpinFor(BbWait::SpinCycles(), done)) {
            progress.Wait(counter, target, done);
        }
    }

    void WaitForSpace(u64 at, u64 size) {
        if (BbWait::Spinning()) {
            while (at + size - consumed.load(std::memory_order_acquire) > Capacity) {
                BbCpu::Pause();
            }
            return;
        }
        const u64 needed = at + size > Capacity ? at + size - Capacity : 0;
        SleepUntil(Progress::Position, needed, [this, at, size] {
            return at + size - consumed.load(std::memory_order_acquire) <= Capacity;
        });
    }

    /// Stage B: publishes its position and wakes stage A when it sleeps in a wait above.
    void PublishConsumed(u64 at) {
        consumed.store(at, std::memory_order_release);
        progress.Publish(at, consumed_packets.load(std::memory_order_relaxed));
    }

    void Run(std::stop_token stop) {
        Common::SetCurrentThreadName("bb:DrawRec");
        on_stage_b = true;
        BbSections::recording_thread = true;
        stage_b_tid.store(static_cast<u32>(gettid()), std::memory_order_release);
        u64 at = 0;
        while (true) {
            BbPlace::Keep();
            // Packets follow each other within microseconds while a frame is decoded: spin,
            // and sleep only after a longer pause (between frames).
            u64 available = published.load(std::memory_order_acquire);
            if (available == at) {
                // With few hardware threads (Steam Deck: 8) a long spin takes time from the
                // game's own threads. BB_PIPE_SPIN_US overrides. bbport: BB_SPIN_US by default
                // (BB_SPIN_WAITS=1: the old 200/50 us), timed with the cycle counter (the clock
                // call cost more than the spin hints between two reads).
                static const bool spin_waits = BbWait::Spinning();
                static const auto spin_time = std::chrono::microseconds([] {
                    if (const char* env = std::getenv("BB_PIPE_SPIN_US")) {
                        return std::max(0, std::atoi(env));
                    }
                    if (!spin_waits) {
                        return static_cast<int>(BbWait::SpinMicros());
                    }
                    return BbThreads::Available() >= 12 ? 200 : 50;
                }());
                static const u64 spin_cycles = BbCpu::MicrosToCycles(spin_time.count());
                const auto spin_until = spin_waits ? std::chrono::steady_clock::now() + spin_time
                                                   : std::chrono::steady_clock::time_point{};
                const u64 spin_until_cycles = spin_waits ? 0 : BbCpu::Cycles() + spin_cycles;
                for (u32 spins = 1; available == at; ++spins) {
                    if (stop.stop_requested()) {
                        return;
                    }
                    BbCpu::Pause();
                    if (!(spins & 255) &&
                        (spin_waits ? std::chrono::steady_clock::now() >= spin_until
                                    : BbCpu::Cycles() >= spin_until_cycles)) {
                        const u32 seen = wake.load(std::memory_order_seq_cst);
                        sleeping.store(true, std::memory_order_seq_cst);
                        if (published.load(std::memory_order_seq_cst) == at &&
                            !stop.stop_requested()) {
                            wake.wait(seen, std::memory_order_seq_cst);
                        }
                        sleeping.store(false, std::memory_order_relaxed);
                    }
                    available = published.load(std::memory_order_acquire);
                }
            }
            const auto* header = reinterpret_cast<const Header*>(ring.get() + at % Capacity);
            if (header->size == 0) {
                at += Capacity - at % Capacity;
                PublishConsumed(at);
                continue;
            }
            const u64 start = BbCpu::Cycles();
            handler(context, reinterpret_cast<const u8*>(header + 1), header->payload);
            busy_cycles.fetch_add(BbCpu::Cycles() - start, std::memory_order_relaxed);
            at += header->size;
            if (const IdleHook hook = idle_hook.load(std::memory_order_acquire);
                hook && published.load(std::memory_order_acquire) == at) {
                hook(idle_context);
            }
            consumed_packets.fetch_add(1, std::memory_order_release);
            PublishConsumed(at);
        }
    }

    static inline thread_local bool on_stage_b = false;
    Handler handler;
    void* context;
    std::unique_ptr<u8[]> ring;
    u64 head = 0; ///< stage A's write position
    u32 pending_size = 0;
    alignas(64) std::atomic<u64> published{0};
    alignas(64) std::atomic<u64> consumed{0};
    std::atomic<u64> consumed_packets{0}; ///< packets stage B has run (NextPacket numbers)
    Progress progress;                    ///< stage A sleeps on it for `consumed` (Drain etc.)
    alignas(64) std::atomic<u32> wake{0};
    std::atomic<bool> sleeping{false};
    std::atomic<u32> stage_b_tid{0};
    std::atomic<IdleHook> idle_hook{nullptr};
    void* idle_context = nullptr;
    std::jthread thread;
};

} // namespace Vulkan
