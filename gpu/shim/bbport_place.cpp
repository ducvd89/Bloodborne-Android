// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: puts the threads on the cores bbport_place.h names. A thread is placed when it gets its name; the threads with a
// loop of ours look after themselves (Keep), and bb:Place looks at all of them every four seconds: Android gives them all
// cores again when the app changes between foreground and background, and the Thor's performance service while it plays.
#include "bbport_place.h"

#ifdef __linux__
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "bbport_threads.h"

namespace BbPlace {
namespace {
struct State {
    std::mutex lock;
    Placement placement;
    Mask all = 0;
    bool drawing = false; ///< bb:DrawRec is there: whatever counts cores at the start has counted them
};
State& S() {
    static State state;
    return state;
}
thread_local int my_role = -2; ///< -2: not looked at yet; -1: not ours

Mask Read(int tid) {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(tid, sizeof(set), &set) != 0) return 0;
    Mask mask = 0;
    for (int c = 0; c < 64; ++c) {
        if (CPU_ISSET(c, &set)) mask |= Mask{1} << c;
    }
    return mask;
}
bool Write(int tid, Mask mask) {
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int c = 0; c < 64; ++c) {
        if (mask >> c & 1) CPU_SET(c, &set);
    }
    return sched_setaffinity(tid, sizeof(set), &set) == 0;
}
std::string Text(Mask mask) {
    std::string out;
    for (int c = 0; c < 64; ++c) {
        if (mask >> c & 1) out += (out.empty() ? "" : ",") + std::to_string(c);
    }
    return out;
}
std::string NameOf(int tid) {
    char path[48], name[32] = "";
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    if (std::FILE* const f = std::fopen(path, "r")) {
        if (std::fgets(name, sizeof(name), f)) name[std::strcspn(name, "\n")] = 0;
        std::fclose(f);
    }
    return name;
}

std::vector<int> Threads() {
    std::vector<int> out;
    if (DIR* const tasks = opendir("/proc/self/task")) {
        while (const dirent* const entry = readdir(tasks)) {
            if (const int tid = std::atoi(entry->d_name); tid > 0) out.push_back(tid);
        }
        closedir(tasks);
    }
    return out;
}

/// Every thread to its cores, once bb:DrawRec is there (State::lock held).
void Start() {
    Placement& p = S().placement;
    p.Choose();
    p.All();
    holding.store(true, std::memory_order_release);
    const auto cores = [&](Role r) { return Text(p.wanted[r].load(std::memory_order_relaxed)); };
    std::printf("Placement: drawing on cores %s; game, commands and recording %s; job workers %s; draw preparation %s; "
                "sound, files, showing %s; the others %s (%zu threads; BB_CPU_PLACE=off: all cores)\n",
                cores(Draw).c_str(), cores(Game).c_str(), cores(Job).c_str(), cores(Prepare).c_str(),
                cores(Light).c_str(), cores(Other).c_str(), p.placed.size());
}

void Loop() {
    pthread_setname_np(pthread_self(), "bb:Place");
    State& s = S();
    Placement& p = s.placement;
    for (int round = 1;; ++round) {
        std::this_thread::sleep_for(std::chrono::seconds(4));
        std::scoped_lock lk{s.lock};
        p.All();
        if (round % 15 == 0) { // about once a minute
            unsigned all = 0, drawing = 0;
            for (int r = 0; r < NumRoles; ++r) {
                const unsigned n = p.put_back[r].exchange(0, std::memory_order_relaxed);
                all += n;
                if (r == Draw) drawing = n;
            }
            if (all) {
                std::printf("Placement: put back %u times in the last minute after the system gave a thread other cores "
                            "(bb:DrawRec %u)\n",
                            all, drawing);
            }
        }
    }
}

/// The chip's groups and the player's choice, once.
void Init() {
    static std::once_flag once;
    std::call_once(once, [] {
        State& s = S();
        Placement& p = s.placement;
        p.system = {Read, Write, NameOf, Threads, int(getpid())};
        const long count = sysconf(_SC_NPROCESSORS_CONF);
        std::vector<std::uint64_t> clocks;
        for (long c = 0; c < count && c < 64; ++c) {
            char path[80];
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%ld/cpufreq/cpuinfo_max_freq", c);
            unsigned long long khz = 0;
            if (std::FILE* const f = std::fopen(path, "r")) {
                if (std::fscanf(f, "%llu", &khz) != 1) khz = 0;
                std::fclose(f);
            }
            clocks.push_back(khz);
            s.all |= Mask{1} << c;
        }
        p.groups = GroupsOf(clocks);
        if (const char* const only = std::getenv("BB_THOR_CPUS")) p.allowed = CoresOfList(only) & s.all;
        if (!p.allowed) p.allowed = s.all;
        const char* const asked = std::getenv("BB_CPU_PLACE");
        const int mode = ModeOf(asked ? asked : "");
#ifdef __ANDROID__
        constexpr Mode usual = Mode::On;
#else
        constexpr Mode usual = Mode::Off; // a PC's hybrid processor also has three groups by its clocks: never measured
#endif
        p.mode = mode >= 0 ? Mode(mode) : usual;
        const char* const comm = std::getenv("BB_GPUCOMM_CPUS");
        p.own_comm = comm && *comm;
        if (p.mode == Mode::Off) {
            std::printf("Placement: off\n");
        } else if (!p.groups.Three()) {
            bool known = !clocks.empty();
            for (const auto c : clocks) known = known && c != 0;
            std::printf("Placement: off, %s\n",
                        known ? "this chip has no small, middle and fast cores" : "the cores' top clocks cannot be read");
            p.mode = Mode::Off;
        }
    });
}
} // namespace

void NoteThreadName(const char* name) {
    if (!name) return;
    State& s = S();
    Placement& p = s.placement;
    const bool draw = !std::strcmp(name, "bb:DrawRec");
    if (draw) {
        Init();
        BbThreads::Available(); // counted now at the latest, before any thread has fewer cores
    }
    std::scoped_lock lk{s.lock};
    if (p.system.process == 0) return; // before the renderer: placed with all the others when bb:DrawRec comes
    const int tid = int(gettid());
    my_role = p.RoleOfThread(tid, name);
    if (draw && !s.drawing) {
        s.drawing = true;
        if (p.mode != Mode::Off) {
            Start();
            std::thread(Loop).detach();
        }
    } else if (s.drawing && p.mode != Mode::Off) {
        p.One(tid, name);
    }
}

void KeepNow() {
    Placement& p = S().placement;
    if (my_role == -2) { // named before the renderer was there
        char name[32] = "";
        pthread_getname_np(pthread_self(), name, sizeof(name));
        my_role = p.RoleOfThread(int(gettid()), name);
    }
    if (my_role >= 0) p.Self(my_role);
}

} // namespace BbPlace
#else
namespace BbPlace {
void NoteThreadName(const char*) {}
void KeepNow() {}
} // namespace BbPlace
#endif
