// SPDX-License-Identifier: GPL-2.0-or-later
// gpu/shim/bbport_place.h: the groups of cores by their top clocks, each thread's part by its name, and the cores it gets.
// c++ -std=c++20 -Igpu/shim tests/test_place.cpp -o out/place-test && out/place-test
#undef NDEBUG
#include <cassert>
#include <cstdio>

#include "bbport_place.h"

namespace {
using namespace BbPlace;
struct Thread {
    std::string name;
    Mask has;
};
std::map<int, Thread> process; ///< the model of the system
Mask apps = 0xff;              ///< the cores the app may use at all (its cpuset)
int self = 0;
int writes = 0;
Mask Read(int tid) {
    const auto it = process.find(tid ? tid : self);
    return it == process.end() ? 0 : it->second.has;
}
bool Write(int tid, Mask cores) {
    ++writes;
    if (!(cores & apps)) return false;
    process[tid ? tid : self].has = cores & apps;
    return true;
}
std::string Name(int tid) {
    return process.contains(tid) ? process[tid].name : "";
}
std::vector<int> Threads() {
    std::vector<int> out;
    for (const auto& [tid, t] : process) out.push_back(tid);
    return out;
}

/// The placement held against a system that moves threads, takes cores away and starts and ends threads.
void Hold(const Groups& thor) {
    process = {{100, {"bb-probe", 0xff}},        {101, {"bb:DrawRec", 0xff}}, {102, {"CSChrThread0", 0xff}},
               {103, {"EzWorkPool_Type", 0xff}}, {104, {"bb-probe", 0xff}},   {105, {"shadPS4:GpuComm", 0xff}}};
    static Placement p;
    p.system = {Read, Write, Name, Threads, 100};
    p.groups = thor;
    p.allowed = 0xff;
    p.mode = Mode::FastOnly; // one core: the hardest to hold
    p.Choose();
    p.All();
    const auto has = [](int tid) { return process[tid].has; };
    assert(has(100) == 0x78 && has(101) == 0x80 && has(102) == 0x78 && has(103) == 0x7f && has(104) == 0x78 && has(105) == 0x78);
    assert(p.placed.size() == 6 && p.put_back[Draw] == 0);
    writes = 0;
    p.All();
    assert(writes == 0); // all where they belong: nothing is asked of the system
    // Moved by the system: put back and counted, by the look at all of them and by the thread itself.
    process[101].has = 0xff;
    p.All();
    assert(has(101) == 0x80 && p.put_back[Draw] == 1);
    self = 101;
    process[101].has = 0xff;
    p.Self(Draw);
    assert(has(101) == 0x80 && p.put_back[Draw] == 2);
    p.Self(Draw);
    p.All();
    assert(p.put_back[Draw] == 2);
    // A thread that the drawing thread started has its cores: it gets its own. One that ended is forgotten.
    process[106] = {"driver", 0x80};
    process.erase(103);
    p.All();
    assert(has(106) == 0x7f && p.placed.size() == 6 && !p.placed.contains(103));
    // In the background only small cores are the app's: refused, not asked again a thousand times a second; back after.
    apps = 0x07;
    for (auto& [tid, t] : process) t.has = 0x07;
    p.All();
    assert(has(101) == 0x07 && has(100) == 0x07);
    writes = 0;
    for (int i = 0; i < 90; ++i) p.Self(Draw);
    assert(writes == 1);
    apps = 0xff;
    p.All();
    assert(has(101) == 0x80 && has(100) == 0x78 && has(106) == 0x7f);
    // A core parked: the rest of the group, and that is no moved thread; the core again when it is there.
    apps = 0xbf; // without 6
    for (auto& [tid, t] : process) t.has = 0xbf;
    p.All();
    assert(has(100) == 0x38);
    const unsigned moved = p.put_back[Game];
    p.All();
    assert(has(100) == 0x38 && p.put_back[Game] == moved);
    apps = 0xff;
    p.All();
    assert(has(100) == 0x78);
    // The player's cores, then off: everything allowed again.
    p.allowed = 0xf8;
    p.Choose();
    p.All();
    assert(has(106) == 0x78 && has(101) == 0x80);
    p.allowed = 0xff;
    p.mode = Mode::Off;
    p.Choose();
    p.All();
    for (const auto& [tid, t] : process) assert(t.has == 0xff);
    // Pinned by hand: left alone.
    p.own_comm = true;
    p.mode = Mode::FastOnly;
    process[105].has = 0x40;
    p.Choose();
    p.All();
    assert(has(105) == 0x40 && has(100) == 0x78 && has(101) == 0x80);
}
} // namespace

int main() {
    using namespace BbPlace;
    // Snapdragon 8 Gen 2 (the Thor): three small, four middle, one fast.
    const Groups thor = GroupsOf({2016000, 2016000, 2016000, 2803200, 2803200, 2803200, 2803200, 3187200});
    assert(thor.small == 0x07 && thor.middle == 0x78 && thor.fast == 0x80 && thor.Three());
    // Two fast and six middle, no small; all the same; a clock that cannot be read; none.
    assert(!GroupsOf({3530, 3530, 3530, 3530, 3530, 3530, 4320, 4320}).Three());
    assert(!GroupsOf({2000, 2000, 2000, 2000}).Three());
    assert(!GroupsOf({2016, 2016, 2016, 0, 2803, 2803, 2803, 3187}).Three());
    assert(!GroupsOf({}).Three());

    // The names a running game has (15 characters of each).
    assert(RoleOf("bb-probe", true) == Game && RoleOf("bb:DrawRec", false) == Draw);
    assert(RoleOf("GXRenderThread", false) == Game && RoleOf("MOMainThread", false) == Game);
    assert(RoleOf("bb:VkRecorder", false) == Game && RoleOf("bb:VkRecorder1", false) == Game);
    assert(RoleOf("shadPS4:GpuComm", false) == Game && RoleOf("shadPS4:GpuSche", false) == Other);
    for (const char* const job : {"GXWorker:1", "GXWorker:5", "CSChrThread0", "CSChrThread5", "HavokWorkerThre",
                                  "CSClothThread3", "SpClothVertexUp", "FD4JobWorker:0"}) {
        assert(std::string_view(job).size() <= 15 && RoleOf(job, false) == Job);
    }
    // Loading and the like: any core but the fast one.
    for (const char* const other : {"EzWorkPool_Type", "Core.Res.PostPr", "Core.Res.TaskMa", "CSChrBackInitia", "FaceGenMan"}) {
        assert(RoleOf(other, false) == Other);
    }
    assert(RoleOf("bb:DrawPrep2", false) == Prepare && RoleOf("bb:DrawScan", false) == Light);
    for (const char* const light : {"FMOD mixer thre", "Core.Res.FileLo", "Core.Res.Cachea", "Core.Logging.Ba", "FrpgSaveLoadMan",
                                    "NexusRevolution", "SLSession", "CSTrophy::Async", "DLUserPreferenc", "shadPS4:Present"}) {
        assert(std::string_view(light).size() <= 15 && RoleOf(light, false) == Light);
    }
    assert(RoleOf("bb:PsoCompile", false) == Other && RoleOf("", false) == Other);

    const Mask all = 0xff;
    const auto on = [&](Role r) { return CoresOf(r, Mode::On, thor, all); };
    assert(on(Draw) == 0xf8 && CoresOf(Draw, Mode::FastOnly, thor, all) == 0x80 && on(Game) == 0x78 && on(Job) == 0x78 && on(Prepare) == 0x78); // as measured by hand
    assert(on(Light) == 0x7f && on(Other) == 0x7f);
    assert(CoresOf(Job, Mode::JobsWide, thor, all) == 0x7f && CoresOf(Game, Mode::JobsWide, thor, all) == 0x78);
    assert(CoresOf(Prepare, Mode::HelpersSmall, thor, all) == 0x07 && CoresOf(Light, Mode::HelpersSmall, thor, all) == 0x07);
    assert(CoresOf(Other, Mode::HelpersSmall, thor, all) == 0x7f);
    assert(CoresOf(Draw, Mode::NoFast, thor, all) == 0x78 && CoresOf(Other, Mode::NoFast, thor, all) == 0x7f);

    // Within the player's cores, whatever they are; never none; off, or a chip without three groups: all that are allowed.
    for (int m = 0; m < 6; ++m) {
        for (int r = 0; r < NumRoles; ++r) {
            for (Mask allowed = 1; allowed < 256; ++allowed) {
                const Mask got = CoresOf(Role(r), Mode(m), thor, allowed);
                assert(got != 0 && (got & ~allowed) == 0);
                assert(m != 0 || got == allowed);
                assert(CoresOf(Role(r), Mode(m), Groups{}, allowed) == allowed);
            }
        }
    }
    assert(CoresOf(Draw, Mode::On, thor, 0x7f) == 0x78 && CoresOf(Other, Mode::On, thor, 0xf8) == 0x78);
    assert(CoresOf(Game, Mode::On, thor, 0x87) == 0x87 && CoresOf(Draw, Mode::On, thor, 0x07) == 0x07);

    // BB_THOR_CPUS, a taskset list; what is not one: none given.
    assert(CoresOfList("7") == 0x80 && CoresOfList("3-7") == 0xf8 && CoresOfList("0-2,5") == 0x27 && CoresOfList("70") == 0);
    assert(CoresOfList("") == 0 && CoresOfList("3-") == 0 && CoresOfList("7-3") == 0 && CoresOfList("a") == 0 && CoresOfList("-3") == 0);

    Hold(thor);

    assert(ModeOf("on") == 1 && ModeOf("off") == 0 && ModeOf("no_fast") == 4 && ModeOf("fast_only") == 5 && ModeOf("") == -1 && ModeOf("1") == -1);
    std::printf("PASS\n");
}
