// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_visibility.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "bbport_toggles.h"
#include "core/memory.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

namespace {
constexpr u32 NumSlots = 2048;
/// An answer this many frames after its box was drawn says nothing about the picture any more.
constexpr u32 MaxFrames = 6;

/// On the recording thread, in order with the game's own writes to the counters. False: memory
/// only the game's mapping reaches (written there).
bool Store(VAddr address, const Visibility::Words& words, u32 blocks) {
    const std::size_t bytes = blocks * 2 * sizeof(u64);
    auto* target = reinterpret_cast<void*>(address);
    if (Core::Memory::Instance()->TryWriteBacking(target, words.data(), bytes)) {
        return true;
    }
    std::memcpy(target, words.data(), bytes);
    return false;
}
} // namespace

struct VisibilityTests::Shared {
    explicit Shared(vk::Device device_) : device{device_} {
        pool = Check(device.createQueryPoolUnique({
            .queryType = vk::QueryType::eOcclusion,
            .queryCount = NumSlots,
        }));
        device.resetQueryPool(*pool, 0, NumSlots);
    }

    /// A late answer, unless the counters are no longer those of test `serial`.
    void Write(VAddr address, u32 blocks, u64 serial, bool seen) {
        const std::size_t bytes = blocks * 2 * sizeof(u64);
        Visibility::Words now{}, mark{}, answer{};
        Visibility::Mark(mark, blocks, serial);
        auto* memory = Core::Memory::Instance();
        memory->ReadBacking(address, now.data(), bytes);
        if (std::memcmp(now.data(), mark.data(), bytes) != 0) {
            gone.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        Visibility::Answer(answer, blocks, seen);
        memory->TryWriteBacking(reinterpret_cast<void*>(address), answer.data(), bytes);
        (seen ? visible : hidden).fetch_add(1, std::memory_order_relaxed);
    }

    vk::Device device;
    vk::UniqueQueryPool pool;
    std::atomic<u64> freed{0}; ///< slots below it (absolute) are reset and unused
    std::atomic<u64> visible{0}, hidden{0}, gone{0}, late{0};
    std::array<u64, 4> boxes{}; ///< by Visibility::Box (recording thread)
    u64 no_slot = 0, unpaired = 0;
};

bool VisibilityTests::Wanted() {
    static const bool wanted = [] {
        const char* env = std::getenv("BB_CULL_HIDDEN");
        return env && env[0] == '1';
    }();
    return wanted;
}

VisibilityTests::VisibilityTests(const Instance& instance, Scheduler& scheduler_)
    : scheduler{scheduler_} {
    if (instance.IsHostQueryResetSupported()) {
        shared = std::make_shared<Shared>(instance.GetDevice());
    }
    std::printf("GPU: groups of objects behind walls are %s (BB_CULL_HIDDEN)\n",
                shared ? "left out, as on the console" : "drawn: no host query reset");
}

VisibilityTests::~VisibilityTests() = default;

void VisibilityTests::Event(VAddr address, u32 blocks) {
    blocks = std::min(blocks, Visibility::MaxBlocks);
    if (address % 16 == 0) {
        Begin(address, blocks);
    } else {
        End(address - 8, blocks);
    }
    if (BbStats::enabled && shared) {
        Report();
    }
}

void VisibilityTests::Begin(VAddr address, u32 blocks) {
    open = address;
    ++serial;
    certain = !shared || BbToggle::Experiment(128); // BB_TOGGLE_FILE: all visible, for comparisons
    // In order with the game's own clearing of the counters, which precedes this event.
    Visibility::Words mark{};
    Visibility::Mark(mark, blocks, serial);
    // Without the backing view a late answer could not be written: one at once then.
    certain |= !Store(address, mark, blocks);
}

std::optional<VisibilityTests::Query> VisibilityTests::Measure(Visibility::Box box) {
    if (shared) {
        ++shared->boxes[static_cast<std::size_t>(box)];
    }
    if (certain || box != Visibility::Box::Measure) {
        certain = true;
        return std::nullopt;
    }
    if (next_slot - shared->freed.load(std::memory_order_acquire) >= NumSlots) {
        ++shared->no_slot;
        certain = true;
        return std::nullopt;
    }
    return Query{*shared->pool, static_cast<u32>(next_slot++ % NumSlots)};
}

void VisibilityTests::End(VAddr address, u32 blocks) {
    const u64 first = std::exchange(first_slot, next_slot);
    const u64 count = next_slot - first;
    const bool paired = std::exchange(open, 0) == address;
    const bool measured = paired && !certain && count != 0;
    if (!measured) {
        // At once: the game asks again and again until it has an answer. (Not paired: its begin
        // was not the last one seen.)
        Visibility::Words answer{};
        Visibility::Answer(answer, blocks, true);
        Store(address, answer, blocks);
        if (shared) {
            shared->visible.fetch_add(1, std::memory_order_relaxed);
            shared->unpaired += !paired;
        }
    }
    if (count == 0) {
        return;
    }
    const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
    scheduler.DeferPriorityOperation(
        [shared = shared, address, blocks, serial = serial, first, count, measured, frame] {
            bool seen = false;
            for (u64 i = first; i < first + count; ++i) {
                const u32 slot = static_cast<u32>(i % NumSlots);
                std::array<u64, 2> result{}; // samples, available
                const auto status = shared->device.getQueryPoolResults(
                    *shared->pool, slot, 1, sizeof(result), result.data(), sizeof(result),
                    vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
                seen |= status != vk::Result::eSuccess || result[1] == 0 || result[0] != 0;
                shared->device.resetQueryPool(*shared->pool, slot, 1);
            }
            shared->freed.store(first + count, std::memory_order_release);
            if (!measured) {
                return;
            }
            if (BbStats::frame_number.load(std::memory_order_relaxed) - frame > MaxFrames) {
                shared->late.fetch_add(1, std::memory_order_relaxed);
                seen = true;
            }
            shared->Write(address, blocks, serial, seen);
        });
}

void VisibilityTests::Report() {
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - last).count();
    if (seconds < 5) {
        return;
    }
    last = now;
    auto& s = *shared;
    std::printf("Visibility tests: %.0f/s visible, %.0f/s hidden; boxes: %llu measured, %llu near, "
                "%llu small, %llu at the edge; late %llu, counters gone %llu, no slot %llu, unpaired "
                "%llu\n",
                s.visible.exchange(0) / seconds, s.hidden.exchange(0) / seconds,
                (unsigned long long)s.boxes[0], (unsigned long long)s.boxes[1],
                (unsigned long long)s.boxes[2], (unsigned long long)s.boxes[3],
                (unsigned long long)s.late.exchange(0), (unsigned long long)s.gone.exchange(0),
                (unsigned long long)s.no_slot, (unsigned long long)s.unpaired);
    s.boxes = {};
    s.no_slot = s.unpaired = 0;
}

} // namespace Vulkan
