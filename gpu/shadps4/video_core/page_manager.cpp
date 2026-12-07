// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <boost/container/small_vector.hpp>
#include "bbport_toggles.h"
#include "bbport_fault.h"
#include "bbport_uma.h"
#include "bbport_tex_home.h"
#include "bblayer_write_traps.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/alignment.h"
#include "common/div_ceil.h"
#include "common/error.h"
#include "common/range_lock.h"
#include "common/signal_context.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer.h"
#include <algorithm>
#include <array>
#include <bit>
#include <atomic>
#include <cstdio>
#include <sys/uio.h>
#include <dlfcn.h>
#include <string>
#include <fmt/format.h>
#include "../../../src/guest_cpu.h"
#include <unistd.h>
#include "core/signals.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"

#ifndef _WIN64
#include <sys/mman.h>
#include "common/adaptive_mutex.h"
#else
#include <windows.h>
#endif

#ifdef __linux__
#include <thread>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <unordered_set>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#endif
// bbport: Bionic has no PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP: LockType falls back to a lock that spins
// briefly and then sleeps (Common::SleepMutex).
#include "common/spin_lock.h"

extern "C" void runtime_memory_set_write_watch(uintptr_t address, uint64_t size, int watch);
extern "C" int runtime_memory_vma_info(uintptr_t address, int* prot, int* type, uintptr_t* end);
extern "C" void runtime_memory_set_page_protected(uintptr_t address, uint64_t size, int is_protected);

namespace VideoCore {

constexpr size_t PM_PAGE_SIZE = 4_KB;
constexpr size_t PM_PAGE_BITS = 12;

namespace {
/// bbport: write fault sites (guest code), an open-addressing table keyed by the instruction.
struct FaultSite {
    std::atomic<u64> rip{0};
    std::atomic<u64> caller{0};
    std::atomic<u64> count{0};
    std::atomic<u64> last_address{0};
};
std::array<FaultSite, 512> fault_sites;
std::atomic<u64> fault_sites_dropped{0};
// bbport: the game's image where it is mapped (guest_cpu_image_base). It used to be taken as
// 0x800000000, but the runtime maps it where its low allocator puts it (0x800104000 in these
// sessions): every reported site and caller was 0x104000 past the eboot's address.
constexpr u64 GuestImageSpan = 0x10000000ull;
u64 GuestImageBase() {
    const u64 base = guest_cpu_image_base();
    return base ? base : 0x800000000ull;
}
constexpr u64 HostSite = 1ull << 63;
constexpr u64 ReadSite = 1ull << 62; ///< a read fault (BB_READBACKS=2 protects GPU data from reads)

/// "+offset" for guest code, the symbol for host code.
std::string SiteName(u64 key) {
    const char* access = key & ReadSite ? "read:" : "";
    key &= ~ReadSite;
    if (!(key & HostSite)) {
        return fmt::format("{}+{:#x}", access, key);
    }
    const u64 address = key & ~HostSite;
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(address), &info) && info.dli_sname) {
        return fmt::format("{}host:{}+{:#x}", access, info.dli_sname, address - u64(info.dli_saddr));
    }
    if (info.dli_fname) {
        return fmt::format("{}host:{}+{:#x}", access, info.dli_fname, address - u64(info.dli_fbase));
    }
    return fmt::format("{}host:{:#x}", access, address);
}

/// The write fault this thread is handling (guest offsets; 0: none).
thread_local u64 current_fault_rip = 0, current_fault_caller = 0;

/// Guest code that wrote image (texture) memory: keyed by instruction and image.
struct ImageFaultSite {
    std::atomic<u64> key{0}; // a mix of the site and the image address
    std::atomic<u64> rip{0}, caller{0}, count{0}, image{0}, size{0};
    std::atomic<u32> width{0}, height{0}, format{0}, tiling{0};
};
std::array<ImageFaultSite, 256> image_fault_sites;

/// Returns the faulting instruction: guest code's address, or the host's.
u64 NoteFaultSite(void* context, VAddr address) {
    GuestRegs regs{};
    const int in_guest = guest_cpu_signal_regs(context, &regs);
    const u64* g = regs.gpr;
    current_fault_rip = 0;
    const u64 rip = in_guest == GUEST_CPU_IN_GUEST ? regs.rip : u64(guest_cpu_host_pc(context));
    const u64 GuestImage = GuestImageBase(), GuestImageEnd = GuestImage + GuestImageSpan;
    const bool guest_code = rip >= GuestImage && rip < GuestImageEnd;
    u64 caller = 0;
    if (in_guest == GUEST_CPU_IN_HOST_CALL) {
        // Host code the game called: regs.rip is its return address into the game.
        if (regs.rip >= GuestImage && regs.rip < GuestImageEnd) {
            caller = regs.rip;
        }
    } else if (guest_code) {
        // The caller: [rbp + 8] when the guest code keeps frames (its memcpy-like leaves do not).
        u64 saved[2] = {};
        iovec local{saved, sizeof(saved)}, remote{reinterpret_cast<void*>(g[GUEST_RBP]), sizeof(saved)};
        if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == ssize_t(sizeof(saved)) &&
            saved[1] >= GuestImage && saved[1] < GuestImageEnd) {
            caller = saved[1];
        }
    } else {
        // Host code (a libc import the port runs natively, the runtime): the first guest return
        // address on the stack is its guest caller.
        std::array<u64, 64> stack{};
        iovec local{stack.data(), sizeof(stack)},
            remote{reinterpret_cast<void*>(g[GUEST_RSP]), sizeof(stack)};
        const ssize_t got = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
        for (ssize_t i = 0; i < got / 8; ++i) {
            if (stack[i] >= GuestImage && stack[i] < GuestImageEnd) {
                caller = stack[i];
                break;
            }
        }
    }
    // Guest code: its offset in the image; host code: its address with HostSite set.
    const u64 key = (guest_code ? rip - GuestImage : rip | HostSite) |
                    (Common::IsWriteError(context) ? 0 : ReadSite);
    current_fault_rip = key;
    current_fault_caller = caller ? caller - GuestImage : 0;
    for (u64 i = 0, slot = (key * 0x9E3779B97F4A7C15ull) >> 55; i < fault_sites.size(); ++i) {
        auto& site = fault_sites[(slot + i) % fault_sites.size()];
        u64 expected = 0;
        if (site.rip.load(std::memory_order_relaxed) == key ||
            site.rip.compare_exchange_strong(expected, key)) {
            site.caller.store(caller ? caller - GuestImage : 0, std::memory_order_relaxed);
            site.last_address.store(address, std::memory_order_relaxed);
            site.count.fetch_add(1, std::memory_order_relaxed);
            return rip;
        }
    }
    fault_sites_dropped.fetch_add(1, std::memory_order_relaxed);
    return rip;
}
} // namespace

static void ReportImageFaultSites() {
    bool any = false;
    for (auto& site : image_fault_sites) {
        const u64 count = site.count.exchange(0, std::memory_order_relaxed);
        if (count == 0) {
            continue;
        }
        std::printf("%s %s (from +%#llx) %llu into image %#llx size %llu %ux%u fmt %u tile %u",
                    any ? ";" : "Image write sites (guest code -> texture, this window):",
                    SiteName(site.rip.load()).c_str(), (unsigned long long)site.caller.load(),
                    (unsigned long long)count, (unsigned long long)site.image.load(),
                    (unsigned long long)site.size.load(), site.width.load(), site.height.load(),
                    site.format.load(), site.tiling.load());
        any = true;
    }
    if (any) {
        std::printf("\n");
    }
}

void PageManager::NoteImageFault(VAddr image_address, u64 image_size, u32 width, u32 height,
                                 u32 format, u32 tiling) {
    if (current_fault_rip == 0) {
        return;
    }
    const u64 key = (current_fault_rip * 0x9E3779B97F4A7C15ull) ^ image_address;
    for (u64 i = 0, slot = (key * 0x9E3779B97F4A7C15ull) >> 56; i < image_fault_sites.size(); ++i) {
        auto& site = image_fault_sites[(slot + i) % image_fault_sites.size()];
        u64 expected = 0;
        if (site.key.load(std::memory_order_relaxed) == key ||
            site.key.compare_exchange_strong(expected, key)) {
            site.rip.store(current_fault_rip, std::memory_order_relaxed);
            site.caller.store(current_fault_caller, std::memory_order_relaxed);
            site.image.store(image_address, std::memory_order_relaxed);
            site.size.store(image_size, std::memory_order_relaxed);
            site.width.store(width, std::memory_order_relaxed);
            site.height.store(height, std::memory_order_relaxed);
            site.format.store(format, std::memory_order_relaxed);
            site.tiling.store(tiling, std::memory_order_relaxed);
            site.count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

void PageManager::ReportFaultSites() {
    struct Row {
        u64 rip, caller, count, address;
    };
    std::array<Row, 512> rows{};
    std::size_t n = 0;
    u64 total = 0;
    for (auto& site : fault_sites) {
        const u64 count = site.count.exchange(0, std::memory_order_relaxed);
        if (count != 0) {
            rows[n++] = {site.rip.load(), site.caller.load(), count, site.last_address.load()};
            total += count;
        }
    }
    if (total == 0) {
        return;
    }
    ReportImageFaultSites();
    std::sort(rows.begin(), rows.begin() + n, [](const Row& a, const Row& b) { return a.count > b.count; });
    std::printf("Write fault sites (guest code, this window): %llu faults", (unsigned long long)total);
    for (std::size_t i = 0; i < std::min<std::size_t>(n, 12); ++i) {
        std::printf("%s %s (from +%#llx) %llu at %#llx", i ? ";" : ":",
                    SiteName(rows[i].rip).c_str(), (unsigned long long)rows[i].caller,
                    (unsigned long long)rows[i].count, (unsigned long long)rows[i].address);
    }
    std::printf("\n");
}

// bbport: with the game's memory in place (no write tracking), the pages under images are
// trapped for writes (BbLayer::WriteTraps::Image): a write nobody announced (the game's own copy
// loops, its heap over an old texture) still reaches the texture cache, on any game and GPU,
// without hooks in the game's code; the hooks and the libc wrappers only make it sooner.
// BB_IMAGE_TRAPS=0: announced writes only, as before. Latched at the first use: the counts must
// match their traps for the whole run.
static bool ImageTraps() {
    static const bool on = [] {
        const char* env = std::getenv("BB_IMAGE_TRAPS");
        const bool enabled = !(env && env[0] == '0') && VideoCore::GuestInPlace() &&
                             !VideoCore::WriteTracking() && !VideoCore::WriteVerify();
        if (enabled) {
            std::printf("Guest memory: writes under images are trapped (BB_IMAGE_TRAPS=0: "
                        "announced writes only)\n");
        }
        return enabled;
    }();
    return on;
}

struct PageManager::Impl {
    struct PageState {
        u8 num_write_watchers : 7;
        // At the moment only buffer cache can request read watchers.
        // And buffers cannot overlap, thus only 1 can exist per page.
        u8 num_read_watchers : 1;

        Core::MemoryPermission WritePerm() const noexcept {
            return num_write_watchers == 0 ? Core::MemoryPermission::Write
                                           : Core::MemoryPermission::None;
        }

        Core::MemoryPermission ReadPerm() const noexcept {
            return num_read_watchers == 0 ? Core::MemoryPermission::Read
                                          : Core::MemoryPermission::None;
        }

        Core::MemoryPermission Perms() const noexcept {
            return ReadPerm() | WritePerm();
        }

        template <s32 delta, bool is_read>
        u8 AddDelta() {
            if constexpr (is_read) {
                if constexpr (delta == 1) {
                    return ++num_read_watchers;
                } else if (delta == -1) {
                    ASSERT_MSG(num_read_watchers > 0, "Not enough watchers");
                    return --num_read_watchers;
                } else {
                    return num_read_watchers;
                }
            } else {
                if constexpr (delta == 1) {
                    return ++num_write_watchers;
                } else if (delta == -1) {
                    ASSERT_MSG(num_write_watchers > 0, "Not enough watchers");
                    return --num_write_watchers;
                } else {
                    return num_write_watchers;
                }
            }
        }
    };

    static constexpr size_t ADDRESS_BITS = 40;
    static constexpr size_t NUM_ADDRESS_PAGES = 1ULL << (40 - PM_PAGE_BITS);
    static constexpr size_t NUM_ADDRESS_LOCKS = NUM_ADDRESS_PAGES / PAGES_PER_LOCK;
    inline static Vulkan::Rasterizer* rasterizer;

    Impl() {
        self = this;
    }
    virtual ~Impl() = default;
    /// bbport BB_UMA: the one instance, for the fault handler (static).
    inline static Impl* self = nullptr;

    virtual void OnMap(VAddr address, size_t size) {
        // No-op
    }

    virtual void OnUnmap(VAddr address, size_t size) {
        // No-op
    }

    virtual void Protect(VAddr address, size_t size, Core::MemoryPermission perms) = 0;

    /// bbport BB_FAULT_PREPARE: Protect, and the runtime told which pages now trap writes (it
    /// announces the writes it does for the game to the GPU side first, instead of faulting).
    /// Only with write tracking (the copy memory model): else nothing is protected.
    void ApplyProtect(VAddr address, size_t size, Core::MemoryPermission perms) {
        static const bool tell_runtime = BbFault::Prepare() && VideoCore::WriteTracking();
        if (tell_runtime) {
            runtime_memory_set_page_protected(address, size,
                                              !True(perms & Core::MemoryPermission::Write));
        }
        // bbport BB_UMA: the runtime's mprotect for this manager ignores the write traps (the last
        // change wins): pages of armed blocks it lets go stay read-only for UmaWatch.
        if (True(perms & Core::MemoryPermission::Write) && VideoCore::UmaActive() &&
            BbUma::Dynamic::AnyWatched(address, size)) {
            UmaProtect(address, size, perms);
            return;
        }
        Protect(address, size, perms);
    }

    /// bbport BB_UMA: Protect for pages this manager lets go (`perms` allows writes) in watched
    /// blocks: armed blocks (not dynamic) keep the UmaWatch trap (read-only, the trap set where it
    /// was not: pages that were denied reads when armed); in dynamic ones it is lifted first.
    void UmaProtect(VAddr address, size_t size, Core::MemoryPermission perms) {
        using BbLayer::WriteTraps::Reason;
        const auto flush = [&](VAddr from, VAddr to, bool keep) {
            if (from >= to) {
                return;
            }
            if (keep) {
                Protect(from, to - from, perms & ~Core::MemoryPermission::Write);
                BbLayer::WriteTraps::Set(from, to - from, BbLayer::WriteTraps::UmaWatch, true);
                return;
            }
            bool trapped = false;
            for (VAddr p = from; p < to && !trapped; p += PM_PAGE_SIZE) {
                trapped = BbLayer::WriteTraps::Reasons(p) & BbLayer::WriteTraps::UmaWatch;
            }
            if (trapped) {
                BbLayer::WriteTraps::Set(from, to - from, BbLayer::WriteTraps::UmaWatch, false);
            }
            Protect(from, to - from, perms);
        };
        const VAddr end = address + size;
        VAddr run = address;
        int run_keep = -1;
        for (VAddr p = address; p < end; p += PM_PAGE_SIZE) {
            const u64 block = p >> BbUma::Dynamic::BlockShift;
            const int keep =
                BbUma::Dynamic::Armed(block) && !BbUma::Dynamic::IsDynamic(block) ? 1 : 0;
            if (run_keep >= 0 && keep != run_keep) {
                flush(run, p, run_keep == 1);
                run = p;
            }
            run_keep = keep;
        }
        flush(run, end, run_keep == 1);
    }

    /// The pages of [from, to) (page aligned), under their locks: `f(first_page, end_page)`. A
    /// 2 MiB region lies under one lock (PAGES_PER_LOCK pages: 4 MiB).
    template <typename F>
    void WithPages(VAddr from, VAddr to, F&& f) {
        const size_t page = from >> PM_PAGE_BITS;
        const size_t page_end = std::min<size_t>(to >> PM_PAGE_BITS, NUM_ADDRESS_PAGES);
        if (page >= page_end) {
            return;
        }
        const auto lock_start = locks.begin() + (page / PAGES_PER_LOCK);
        const auto lock_end = locks.begin() + Common::DivCeil(page_end, PAGES_PER_LOCK);
        Common::RangeLockGuard lk(lock_start, lock_end);
        f(page, page_end);
    }

    /// Calls `f(from, to)` for the runs of pages in [page, page_end) where `pick(page)` holds.
    template <typename Pick, typename F>
    static void ForEachPageRun(size_t page, size_t page_end, Pick&& pick, F&& f) {
        size_t run = 0, run_pages = 0;
        for (size_t p = page; p < page_end; ++p) {
            if (pick(p)) {
                if (run_pages == 0) {
                    run = p;
                }
                ++run_pages;
                continue;
            }
            if (run_pages != 0) {
                f(VAddr(run) << PM_PAGE_BITS, VAddr(run + run_pages) << PM_PAGE_BITS);
                run_pages = 0;
            }
        }
        if (run_pages != 0) {
            f(VAddr(run) << PM_PAGE_BITS, VAddr(run + run_pages) << PM_PAGE_BITS);
        }
    }

    /// The bits of the blocks of [from, to) (inside region `region`), bit i = block i of it.
    static u32 RegionBlockMask(u64 region, VAddr from, VAddr to) {
        using namespace BbUma::Dynamic;
        const VAddr base = VAddr(region) << RegionShift;
        if (from >= to) {
            return 0;
        }
        const u64 lo = (from - base) >> BlockShift, hi = (to - 1 - base) >> BlockShift; // inclusive
        const u64 bits = (hi == 63 ? ~u64{0} : (u64{2} << hi) - 1) & ~((u64{1} << lo) - 1);
        return static_cast<u32>(bits);
    }

    bool UmaArm(VAddr addr, u64 size, VAddr clip_begin, VAddr clip_end) {
        using namespace BbUma::Dynamic;
        if (size == 0) {
            return true;
        }
        bool covered = true;
        const u64 first_region = addr >> RegionShift, last_region = (addr + size - 1) >> RegionShift;
        for (u64 region = first_region; region <= last_region; ++region) {
            const VAddr base = VAddr(region) << RegionShift, top = base + RegionBytes;
            // The region within the binding's mapping and granule, in whole blocks (the old
            // per-block traps covered whole blocks too).
            const VAddr lo = std::max(base, clip_begin & ~(BlockBytes - 1));
            const VAddr hi = std::min(top, Common::AlignUp(clip_end, BlockBytes));
            const u32 span = RegionBlockMask(region, lo, hi);
            const u32 need = RegionBlockMask(region, std::max(base, addr), std::min(top, addr + size));
            // Lock-free reads first: nearly every call finds its region armed already.
            const u32 armed = RegionArmed(region), dynamic = RegionDynamic(region);
            const u32 missing = (span | need) & ~armed & ~dynamic;
            if (missing == 0) {
                continue;
            }
            if (!BbUma::Maps::ArmingAllowed()) {
                covered = covered && (need & ~armed) == 0;
                continue;
            }
            const u32 fresh = ArmBlocks(region, missing);
            if (fresh == 0) {
                continue; // armed by another thread meanwhile, or dynamic
            }
            BbUma::counters.watch_armed.fetch_add(static_cast<u64>(std::popcount(fresh)),
                                                  std::memory_order_relaxed);
            if ((armed & span) == 0) {
                BbUma::counters.armed_regions.fetch_add(1, std::memory_order_relaxed);
            }
            BbUma::Maps::NoteArmed();
            // One trap over the region's fresh blocks: one read-only mapping (adjacent read-only
            // ones merge). Pages denied reads (readbacks) would become readable under a read-only
            // trap: left out, they get the trap when this manager lets them go (UmaProtect).
            WithPages(base, top, [&](size_t page, size_t page_end) {
                const size_t base_page = base >> PM_PAGE_BITS;
                ForEachPageRun(
                    page, page_end,
                    [&](size_t p) {
                        const u64 bit = (p - base_page) >> (BlockShift - PM_PAGE_BITS);
                        return ((fresh >> bit) & 1) != 0 && cached_pages[p].num_read_watchers == 0;
                    },
                    [](VAddr from, VAddr to) {
                        BbLayer::WriteTraps::Set(from, to - from, BbLayer::WriteTraps::UmaWatch,
                                                 true);
                    });
            });
        }
        return covered;
    }

    void UmaNoteWrite(VAddr addr, u64 size, bool fault) {
        using namespace BbUma::Dynamic;
        if (size == 0 || !AnyWatched(addr, size)) {
            return;
        }
        (fault ? BbUma::counters.watch_faults : BbUma::counters.watch_notes)
            .fetch_add(1, std::memory_order_relaxed);
        // Lifted where this manager does not restrict the page: the game's protection comes back.
        // Pages it restricts keep the trap's bit until it lets them go (UmaProtect), else the lift
        // would drop its protection with ours. Runs of pages: one mprotect each, and the lifted
        // pages merge back into the mapping around them.
        const auto lift = [&](VAddr from, VAddr to) {
            WithPages(from, to, [&](size_t page, size_t page_end) {
                ForEachPageRun(
                    page, page_end,
                    [&](size_t p) {
                        return cached_pages[p].num_write_watchers == 0 &&
                               cached_pages[p].num_read_watchers == 0 &&
                               (BbLayer::WriteTraps::Reasons(VAddr(p) << PM_PAGE_BITS) &
                                BbLayer::WriteTraps::UmaWatch);
                    },
                    [](VAddr from, VAddr to) {
                        BbLayer::WriteTraps::Set(from, to - from, BbLayer::WriteTraps::UmaWatch,
                                                 false);
                    });
            });
        };
        const u64 first_region = addr >> RegionShift, last_region = (addr + size - 1) >> RegionShift;
        for (u64 region = first_region; region <= last_region; ++region) {
            const VAddr base = VAddr(region) << RegionShift, top = base + RegionBytes;
            // Only where the written blocks are watched (a region armed in part, clipped to a
            // mapping, keeps its other part to itself).
            const u32 written = RegionBlockMask(region, std::max(base, addr), std::min(top, addr + size));
            if (((RegionArmed(region) | RegionDynamic(region)) & written) == 0) {
                continue;
            }
            // A write in an armed region: all of it dynamic, its trap lifted on all of it at once.
            const Marked marked = MarkRegion(region);
            if (marked.fresh || marked.had_armed) {
                lift(base, top);
                continue;
            }
            // Dynamic already: only bits left behind (pages this manager held then) on the pages
            // written now.
            const VAddr from = std::max(base, addr & ~VAddr(PM_PAGE_SIZE - 1));
            const VAddr to = std::min(top, Common::AlignUp(addr + size, PM_PAGE_SIZE));
            lift(from, to);
        }
    }

    static bool GuestFaultSignalHandler(void* context, void* fault_address) {
        const auto addr = reinterpret_cast<VAddr>(fault_address);
        const u64 rip = NoteFaultSite(context, addr);
        // bbport: the draw recording thread handles its faults inline too (vk_draw_pipe.h).
        const auto is_gpu_thread = rasterizer->IsGpuSideThread();
        if (is_gpu_thread) {
            BbStats::gpu_signal_faults.fetch_add(1, std::memory_order_relaxed);
        }
        // Traps on reads too (no access, BbLayer::WriteTraps::NoAccess): their owner first.
        // bbport BB_TEX_HOME: a homed texture page: re-tiled back first (any other handling would
        // see a hole), then the access runs again (and faults again if this manager protects it).
        if (BbTexHome::Active() &&
            (BbLayer::WriteTraps::Reasons(addr) & BbLayer::WriteTraps::TexHome)) {
            const auto handler = BbTexHome::fault_handler.load(std::memory_order_acquire);
            return handler && handler(context, addr);
        }
        if (BbLayer::WriteTraps::Reasons(addr) & BbLayer::WriteTraps::VramData) {
            return rasterizer->OnVramDataAccess(addr, is_gpu_thread);
        }
        if (BbLayer::WriteTraps::Reasons(addr) & BbLayer::WriteTraps::QueryReads) {
            return rasterizer->OnOcclusionPageAccess(
                addr, u64(reinterpret_cast<uintptr_t>(Common::GetRip(context))),
                Common::IsWriteError(context), is_gpu_thread);
        }
        if (Common::IsWriteError(context)) {
            // bbport BB_UMA: memory bound in place through a shared granule's buffer, written by the
            // CPU: its 2 MiB region is dynamic from now on (copies) and the one-shot trap goes on
            // all of it. Where this
            // manager protects the page too, its own handling below lets the page go (and lifts the
            // trap's bit with it, UmaProtect); else the write runs again now.
            if (VideoCore::UmaActive() &&
                (BbLayer::WriteTraps::Reasons(addr) & BbLayer::WriteTraps::UmaWatch)) {
                const VAddr page_addr = addr & ~VAddr(PM_PAGE_SIZE - 1);
                self->UmaNoteWrite(page_addr, PM_PAGE_SIZE, true);
                if (!(BbLayer::WriteTraps::Reasons(addr) & BbLayer::WriteTraps::UmaWatch)) {
                    return true;
                }
                // A bit without marks (the mapping changed under it) and nothing of this
                // manager's there: only ours, lifted, or the write would fault forever.
                const auto& state = self->cached_pages[page_addr >> PM_PAGE_BITS];
                if (state.num_write_watchers == 0 && state.num_read_watchers == 0) {
                    BbLayer::WriteTraps::Set(page_addr, PM_PAGE_SIZE, BbLayer::WriteTraps::UmaWatch,
                                             false);
                    return true;
                }
            }
            if (ImageTraps() &&
                !(BbLayer::WriteTraps::Reasons(addr) & BbLayer::WriteTraps::Image)) {
                // Not an image's trap: another owner's being lifted by another thread, or one
                // lifted meanwhile (the write runs again), or a write the game may not do.
                int prot = 0, type = -1;
                uintptr_t end = 0;
                return runtime_memory_vma_info(addr, &prot, &type, &end) && (prot & 0x2);
            }
            BbStats::Timer timer{BbStats::t_write_faults};
            const bool handled = rasterizer->OnWriteFault(addr, is_gpu_thread, rip);
            current_fault_rip = 0;
            return handled;
        } else {
            BbStats::read_faults.fetch_add(1, std::memory_order_relaxed);
            BbStats::Timer timer{BbStats::t_read_faults};
            return rasterizer->ReadMemory(addr, 8, is_gpu_thread);
        }
        return false;
    }

    template <bool track, bool is_read>
    void UpdatePageWatchers(VAddr addr, u64 size) {
        RENDERER_TRACE;

        size_t page = addr >> PM_PAGE_BITS;
        const u64 page_end = Common::DivCeil(addr + size, PM_PAGE_SIZE);

        // Acquire locks for the range of pages
        const auto lock_start = locks.begin() + (page / PAGES_PER_LOCK);
        const auto lock_end = locks.begin() + Common::DivCeil(page_end, PAGES_PER_LOCK);
        Common::RangeLockGuard lk(lock_start, lock_end);

        auto perms = cached_pages[page].Perms();
        u64 range_begin = 0;
        u64 range_bytes = 0;
        u64 potential_range_bytes = 0;

        const auto release_pending = [&] {
            if (range_bytes > 0) {
                RENDERER_TRACE;
                // Perform pending (un)protect action
                ApplyProtect(range_begin << PM_PAGE_BITS, range_bytes, perms);
                range_bytes = 0;
                potential_range_bytes = 0;
            }
        };

        // Iterate requested pages
        const u64 aligned_addr = page << PM_PAGE_BITS;
        const u64 aligned_end = page_end << PM_PAGE_BITS;
        if (!rasterizer->IsMapped(aligned_addr, aligned_end - aligned_addr)) {
            LOG_WARNING(Render,
                        "Tracking memory region {:#x} - {:#x} which is not fully GPU mapped.",
                        aligned_addr, aligned_end);
        }

        for (; page != page_end; ++page) {
            PageState& state = cached_pages[page];

            // Apply the change to the page state
            const u8 new_count = state.AddDelta<track ? 1 : -1, is_read>();

            if (auto new_perms = state.Perms(); new_perms != perms) [[unlikely]] {
                // If the protection changed add pending (un)protect action
                release_pending();
                perms = new_perms;
            } else if (range_bytes != 0) {
                // If the protection did not change, extend the potential range
                potential_range_bytes += PM_PAGE_SIZE;
            }

            // Only start a new range if the page must be (un)protected
            if ((new_count == 0 && !track) || (new_count == 1 && track)) {
                if (range_bytes == 0) {
                    // Start a new potential range
                    range_begin = page;
                    potential_range_bytes = PM_PAGE_SIZE;
                }
                // Extend current range up to potential range
                range_bytes = potential_range_bytes;
            }
        }

        // Add pending (un)protect action
        release_pending();
    }

    template <bool track, bool is_read>
    void UpdatePageWatchersForRegion(VAddr base_addr, RegionBits& mask) {
        RENDERER_TRACE;
        auto start_range = mask.FirstRange();
        auto end_range = mask.LastRange();

        if (start_range.second == end_range.second) {
            // if all pages are contiguous, use the regular UpdatePageWatchers
            const VAddr start_addr = base_addr + (start_range.first << PM_PAGE_BITS);
            const u64 size = (start_range.second - start_range.first) << PM_PAGE_BITS;
            return UpdatePageWatchers<track, is_read>(start_addr, size);
        }

        size_t base_page = (base_addr >> PM_PAGE_BITS);
        ASSERT(base_page % PAGES_PER_LOCK == 0);
        std::scoped_lock lk(locks[base_page / PAGES_PER_LOCK]);
        auto perms = cached_pages[base_page + start_range.first].Perms();
        u64 range_begin = 0;
        u64 range_bytes = 0;
        u64 potential_range_bytes = 0;

        const auto release_pending = [&] {
            if (range_bytes > 0) {
                RENDERER_TRACE;
                // Perform pending (un)protect action
                ApplyProtect((range_begin << PM_PAGE_BITS), range_bytes, perms);
                range_bytes = 0;
                potential_range_bytes = 0;
            }
        };

        // Iterate pages
        for (size_t page = start_range.first; page < end_range.second; ++page) {
            PageState& state = cached_pages[base_page + page];
            const bool update = mask.Get(page);

            // Apply the change to the page state
            const u8 new_count =
                update ? state.AddDelta<track ? 1 : -1, is_read>() : state.AddDelta<0, is_read>();

            if (auto new_perms = state.Perms(); new_perms != perms) [[unlikely]] {
                // If the protection changed add pending (un)protect action
                release_pending();
                perms = new_perms;
            } else if (range_bytes != 0) {
                // If the protection did not change, extend the potential range
                potential_range_bytes += PM_PAGE_SIZE;
            }

            // If the page is not being updated, skip it
            if (!update) {
                continue;
            }

            // If the page must be (un)protected
            if ((new_count == 0 && !track) || (new_count == 1 && track)) {
                if (range_bytes == 0) {
                    // Start a new potential range
                    range_begin = base_page + page;
                    potential_range_bytes = PM_PAGE_SIZE;
                }
                // Extend current rango up to potential range
                range_bytes = potential_range_bytes;
            }
        }

        // Add pending (un)protect action
        release_pending();
    }

    /// bbport ImageTraps: the images over each page; a page is trapped while one is there.
    template <bool track>
    void UpdateImageTraps(VAddr addr, u64 size) {
        std::call_once(image_watchers_once, [this] {
            void* mem = mmap(nullptr, NUM_ADDRESS_PAGES * sizeof(u16), PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            ASSERT_MSG(mem != MAP_FAILED, "image watcher table");
            image_watchers = static_cast<u16*>(mem);
        });
        size_t page = addr >> PM_PAGE_BITS;
        const u64 page_end = Common::DivCeil(addr + size, PM_PAGE_SIZE);
        const auto lock_start = locks.begin() + (page / PAGES_PER_LOCK);
        const auto lock_end = locks.begin() + Common::DivCeil(page_end, PAGES_PER_LOCK);
        Common::RangeLockGuard lk(lock_start, lock_end);
        // Runs of pages whose first image came or last one went: one trap change each.
        u64 run_begin = 0, run_pages = 0;
        const auto flush = [&] {
            if (run_pages != 0) {
                BbLayer::WriteTraps::Set(run_begin << PM_PAGE_BITS, run_pages << PM_PAGE_BITS,
                                         BbLayer::WriteTraps::Image, track);
                run_pages = 0;
            }
        };
        for (; page != page_end; ++page) {
            u16& count = image_watchers[page];
            bool change;
            if constexpr (track) {
                change = count++ == 0;
            } else {
                ASSERT_MSG(count > 0, "image watchers below zero");
                change = --count == 0;
            }
            if (!change) {
                continue;
            }
            if (run_pages != 0 && run_begin + run_pages == page) {
                ++run_pages;
            } else {
                flush();
                run_begin = page;
                run_pages = 1;
            }
        }
        flush();
    }
    u16* image_watchers = nullptr;
    std::once_flag image_watchers_once;

    std::array<PageState, NUM_ADDRESS_PAGES> cached_pages{};
#ifdef PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP
    using LockType = Common::AdaptiveMutex;
#else
    using LockType = Common::SleepMutexOf<BbFault::KindPageManager>; // bbport: waits by lock
#endif
    std::array<LockType, NUM_ADDRESS_LOCKS> locks{};
};

#ifdef __linux__
// bbport: write tracking with userfaultfd write-protection instead of mprotect. mprotect takes
// the address space lock for writing and splits mappings; while guest threads fault on
// per-frame buffers and the GPU thread re-protects uploaded pages, every page fault in the
// process (copy threads included) waits for it. UFFDIO_WRITEPROTECT changes page table bits
// under the lock for reading. Read protection (readbacks) still uses mprotect: userfaultfd
// write-protection cannot deny reads. BB_UFFD=1.
struct UffdImpl : public PageManager::Impl {
private:
    std::jthread ufd_thread;
    int uffd;
    std::mutex read_revoked_mutex;
    std::unordered_set<u64> read_revoked_pages; ///< 4 KiB pages denied reads with mprotect
    std::atomic<size_t> num_read_revoked{0};

public:
    UffdImpl(Vulkan::Rasterizer* rasterizer_) : Impl() {
        rasterizer = rasterizer_;
        uffd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
        if (uffd == -1) {
            LOG_ERROR(Common_Memory,
                      "userfaultfd syscall failed: {}, falling back to signal implementation",
                      Common::GetLastErrorMsg());
            throw std::runtime_error("userfaultfd");
        }

        // Guest memory is a shared memfd mapping: write-protection there needs the shmem
        // feature, and unpopulated pages must be protectable too.
        uffdio_api api{};
        api.api = UFFD_API;
        api.features =
            UFFD_FEATURE_THREAD_ID | UFFD_FEATURE_WP_HUGETLBFS_SHMEM | UFFD_FEATURE_WP_UNPOPULATED;
        if (ioctl(uffd, UFFDIO_API, &api) != 0) {
            LOG_ERROR(Common_Memory,
                      "uffdio_api call failed: {}, falling back to signal implementation",
                      Common::GetLastErrorMsg());
            close(uffd);
            throw std::runtime_error("uffdio_api");
        }

        // Read faults (readbacks) still arrive as signals.
        Core::Signals::Instance()->RegisterAccessViolationHandler(
            GuestFaultSignalHandler, 1u);

        ufd_thread = std::jthread([this](std::stop_token token) { UffdHandler(token); });
        std::printf("GPU: memory tracking with userfaultfd write-protection\n");
    }

    ~UffdImpl() = default;

    void OnMap(VAddr address, size_t size) override {
        uffdio_register reg{};
        reg.range.start = address;
        reg.range.len = size;
        reg.mode = UFFDIO_REGISTER_MODE_WP;
        if (ioctl(uffd, UFFDIO_REGISTER, &reg) == -1) {
            LOG_ERROR(Common_Memory, "Uffdio register {:#x}+{:#x} failed: {}", address, size,
                      Common::GetLastErrorMsg());
        }
    }

    void OnUnmap(VAddr address, size_t size) override {
        uffdio_range range{};
        range.start = address;
        range.len = size;
        ioctl(uffd, UFFDIO_UNREGISTER, &range);
    }

    void Protect(VAddr address, size_t size, Core::MemoryPermission perms) override {
        auto& address_space = Core::Memory::Instance()->GetAddressSpace();
        const bool allow_read = True(perms & Core::MemoryPermission::Read);
        const bool allow_write = True(perms & Core::MemoryPermission::Write);
        const u64 first = address >> 12, last = (address + size + 4095) >> 12;
        if (!allow_read) {
            // Readbacks: deny all access with mprotect.
            address_space.Protect(address, size, Core::MemoryPermission::None);
            std::scoped_lock lk{read_revoked_mutex};
            for (u64 page = first; page < last; ++page) {
                read_revoked_pages.insert(page);
            }
            num_read_revoked.store(read_revoked_pages.size(), std::memory_order_release);
            return;
        }
        if (num_read_revoked.load(std::memory_order_acquire) != 0) {
            std::scoped_lock lk{read_revoked_mutex};
            bool restore = false;
            for (u64 page = first; page < last; ++page) {
                restore |= read_revoked_pages.erase(page) != 0;
            }
            num_read_revoked.store(read_revoked_pages.size(), std::memory_order_release);
            if (restore) {
                address_space.Protect(address, size, Core::MemoryPermission::ReadWrite);
            }
        }
        // Counted like AddressSpace::Protect (BB_FRAME_LOG protect_ms).
        BbStats::Timer timer{BbStats::t_protect};
        BbStats::protect_calls.fetch_add(1, std::memory_order_relaxed);
        BbStats::protect_pages.fetch_add(last - first, std::memory_order_relaxed);
        if (!allow_write) {
            BbStats::protect_revoke_calls.fetch_add(1, std::memory_order_relaxed);
            BbStats::protect_revoke_pages.fetch_add(last - first, std::memory_order_relaxed);
        }
        uffdio_writeprotect wp{};
        wp.range.start = address;
        wp.range.len = size;
        wp.mode = allow_write ? UFFDIO_WRITEPROTECT_MODE_DONTWAKE : UFFDIO_WRITEPROTECT_MODE_WP;
        if (ioctl(uffd, UFFDIO_WRITEPROTECT, &wp) == -1) {
            LOG_ERROR(Common_Memory, "Uffdio writeprotect {:#x}+{:#x} failed: {}", address, size,
                      Common::GetLastErrorMsg());
        }
    }

    void UffdHandler(std::stop_token token) {
        Common::SetCurrentThreadName("bb:Uffd");
        while (!token.stop_requested()) {
            pollfd pollfd{};
            pollfd.fd = uffd;
            pollfd.events = POLLIN;
            // Short timeout so the stop request is seen.
            const int pollres = poll(&pollfd, 1, 100);
            if (pollres <= 0 || !(pollfd.revents & POLLIN)) {
                continue;
            }
            uffd_msg msg;
            const int readret = read(uffd, &msg, sizeof(msg));
            if (readret != sizeof(msg)) {
                continue;
            }
            if (msg.event != UFFD_EVENT_PAGEFAULT) {
                continue;
            }
            const VAddr addr = msg.arg.pagefault.address;
            const auto ptid = msg.arg.pagefault.feat.ptid;
            {
                BbStats::Timer timer{BbStats::t_write_faults};
                rasterizer->OnWriteFault(addr, rasterizer->IsGpuSideThreadId(ptid));
            }
            // Protect() clears with DONTWAKE (it may run for pages nobody waits on).
            uffdio_range wake{};
            wake.start = addr & ~u64(PM_PAGE_SIZE - 1);
            wake.len = PM_PAGE_SIZE;
            ioctl(uffd, UFFDIO_WAKE, &wake);
        }
    }
};
#endif // __linux__

struct SignalImpl : public PageManager::Impl {
    SignalImpl(Vulkan::Rasterizer* rasterizer_) : Impl() {
        rasterizer = rasterizer_;

        // Should be called first (bbport: after BB_VRAM_ACCESS_TRAP, priority 0, diagnostics only).
        constexpr u32 priority = 1;
        Core::Signals::Instance()->RegisterAccessViolationHandler(GuestFaultSignalHandler,
                                                                  priority);
    }

    void Protect(VAddr address, size_t size, Core::MemoryPermission perms) override {
        RENDERER_TRACE;
        // bbport BB_GUEST_IN_PLACE: no page protection; the pages are marked in the runtime's write
        // watch instead, and the writers that check it tell the GPU side (WriteTracking).
        if (!VideoCore::WriteTracking()) {
            runtime_memory_set_write_watch(address, size, !True(perms & Core::MemoryPermission::Write));
            if (!VideoCore::WriteVerify()) {
                return;
            }
        }
        auto* memory = Core::Memory::Instance();
        auto& impl = memory->GetAddressSpace();
        ASSERT_MSG(perms != Core::MemoryPermission::Write,
                   "Attempted to protect region as write-only which is not a valid permission");
        impl.Protect(address, size, perms);
    }

};

PageManager::PageManager(Vulkan::Rasterizer* rasterizer_) {
    BbFault::LogSwitches();
#ifdef __linux__
    // bbport: dma-buf guest memory (BB_GUEST_GPU_MEMORY=1) cannot be write-protected by userfaultfd
    // (anonymous and shmem only): its registration would fail and writes go unseen.
    const char* guest_gpu_memory = std::getenv("BB_GUEST_GPU_MEMORY");
    const bool dma_buf_guest = guest_gpu_memory && guest_gpu_memory[0] == '1';
    if (std::getenv("BB_UFFD") && std::getenv("BB_UFFD")[0] == '1' && dma_buf_guest) {
        std::printf("GPU: userfaultfd off with BB_GUEST_GPU_MEMORY=1 (dma-buf memory)\n");
    } else if (std::getenv("BB_UFFD") && std::getenv("BB_UFFD")[0] == '1') {
        try {
            impl = std::make_unique<UffdImpl>(rasterizer_);
            LOG_INFO(Config, "Memory tracking method: userfaultfd");
            return;
        } catch (const std::runtime_error& e) {
            // if uffd is unsupported, falls back to SignalImpl
        }
    }
    LOG_INFO(Config, "Memory tracking method: signals");
#endif
    impl = std::make_unique<SignalImpl>(rasterizer_);
}

PageManager::~PageManager() = default;

bool PageManager::IsWriteProtected(VAddr address) const {
    const size_t page = address >> PM_PAGE_BITS;
    if (page >= Impl::NUM_ADDRESS_PAGES) {
        return false;
    }
    return impl->cached_pages[page].num_write_watchers != 0;
}

void PageManager::OnGpuMap(VAddr address, size_t size) {
    impl->OnMap(address, size);
}

void PageManager::OnGpuUnmap(VAddr address, size_t size) {
    impl->OnUnmap(address, size);
}

bool PageManager::UmaArm(VAddr addr, u64 size, VAddr clip_begin, VAddr clip_end) const {
    return impl->UmaArm(addr, size, clip_begin, clip_end);
}

void PageManager::UmaNoteWrite(VAddr addr, u64 size) const {
    impl->UmaNoteWrite(addr, size, false);
}

template <bool track>
void PageManager::UpdatePageWatchers(VAddr addr, u64 size) const {
    impl->UpdatePageWatchers<track, false>(addr, size);
    // bbport: only the texture cache comes here (the buffer cache: UpdatePageWatchersForRegion).
    if (ImageTraps()) {
        impl->UpdateImageTraps<track>(addr, size);
    }
}

template <bool track, bool is_read>
void PageManager::UpdatePageWatchersForRegion(VAddr base_addr, RegionBits& mask) const {
    impl->UpdatePageWatchersForRegion<track, is_read>(base_addr, mask);
}

template void PageManager::UpdatePageWatchers<true>(VAddr addr, u64 size) const;
template void PageManager::UpdatePageWatchers<false>(VAddr addr, u64 size) const;
template void PageManager::UpdatePageWatchersForRegion<true, true>(VAddr base_addr,
                                                                   RegionBits& mask) const;
template void PageManager::UpdatePageWatchersForRegion<true, false>(VAddr base_addr,
                                                                    RegionBits& mask) const;
template void PageManager::UpdatePageWatchersForRegion<false, true>(VAddr base_addr,
                                                                    RegionBits& mask) const;
template void PageManager::UpdatePageWatchersForRegion<false, false>(VAddr base_addr,
                                                                     RegionBits& mask) const;

} // namespace VideoCore
