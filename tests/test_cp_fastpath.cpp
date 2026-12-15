// SPDX-License-Identifier: GPL-3.0-or-later
// BB_CP_FASTPATH (gpu/shadps4/video_core/amdgpu/cp_fastpath.h): the batched register walk against
// the regular walk's register effects on hand-built and random PM4 streams (no GPU, no game).
// Each stream is walked twice: once packet by packet as Liverpool::ProcessGraphics does it
// (Pm4Regs::ApplyPacket, and the extent hints for SET_CONTEXT_REG), once with the fast path
// taking every run it can and the regular step taking the rest. The register file, the dirty
// blocks, the checksum and the extent hints must come out the same; verify mode must count no
// mismatch.
//
// Host build without the CMake tree (macOS, Homebrew fmt):
//   clang++ -std=c++20 -UNDEBUG -Igpu/shim -Igpu/shadps4 -Igpu/third_party/gcn/include \
//     -I$(brew --prefix fmt)/include -I.local-deps/root/usr/include tests/test_cp_fastpath.cpp \
//     gpu/shadps4/video_core/amdgpu/cp_fastpath.cpp gpu/shadps4/video_core/amdgpu/regs.cpp \
//     $(brew --prefix fmt)/lib/libfmt.a -o cp-fastpath-test && ./cp-fastpath-test
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "video_core/amdgpu/cp_fastpath.h"
#include "video_core/amdgpu/pm4_cmds.h"

// The logger and the assertion handlers the headers refer to.
namespace Common::Log {
bool ShouldLog(Level) {
    return true;
}
void Write(std::string_view, Level, const char* file, int line, const char*, std::string&& message) {
    std::fprintf(stderr, "%s:%d: %s\n", file, line, message.c_str());
}
} // namespace Common::Log
void assert_fail_impl() {
    std::fprintf(stderr, "assertion failed\n");
    std::abort();
}
void unreachable_impl() {
    std::abort();
}

using namespace AmdGpu;

namespace {

int failures = 0;
#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);          \
            ++failures;                                                                            \
        }                                                                                          \
    } while (false)

u32 Type3(PM4ItOpcode op, u32 body_words) {
    return 3u << 30 | (body_words - 1) << 16 | u32(op) << 8;
}

struct Stream {
    std::vector<u32> words;
    Stream& Packet(PM4ItOpcode op, std::vector<u32> body) {
        words.push_back(Type3(op, u32(body.size())));
        words.insert(words.end(), body.begin(), body.end());
        return *this;
    }
    Stream& Set(PM4ItOpcode op, u32 offset, std::vector<u32> values) {
        values.insert(values.begin(), offset);
        return Packet(op, values);
    }
    Stream& Filler() {
        words.push_back(2u << 30);
        return *this;
    }
};

struct Machine {
    std::unique_ptr<Regs> regs = std::make_unique<Regs>();
    RegDirty dirty;
    u64 checksum = 0x1234;
    std::array<CbDbExtent, NUM_COLOR_BUFFERS> cb{};
    CbDbExtent db{};
    Machine() {
        regs->SetDefaults();
    }
    CpFastPath::State State() {
        return {regs.get(), &dirty, &checksum, &cb, &db};
    }
    /// One packet as the regular walk applies it; returns its size in words.
    u32 Step(const u32* at) {
        const auto* header = reinterpret_cast<const PM4Header*>(at);
        if (header->type == 2) {
            return 1;
        }
        assert(header->type == 3);
        Pm4Regs::ApplyPacket(*regs, header, checksum, &dirty);
        if (header->type3.opcode == PM4ItOpcode::SetContextReg) {
            Pm4Regs::ApplyContextHints(header, cb, db);
        }
        return header->type3.NumWords() + 1;
    }
    bool Same(const Machine& o, std::string& why) const {
        for (u32 i = 0; i < Regs::NumRegs; ++i) {
            if (regs->reg_array[i] != o.regs->reg_array[i]) {
                char text[64];
                std::snprintf(text, sizeof(text), "register %#x: %#x vs %#x", i,
                              regs->reg_array[i], o.regs->reg_array[i]);
                why = text;
                return false;
            }
        }
        if (dirty.blocks != o.dirty.blocks || dirty.reset != o.dirty.reset) {
            why = "dirty blocks";
            return false;
        }
        if (checksum != o.checksum) {
            why = "checksum";
            return false;
        }
        for (u32 i = 0; i < NUM_COLOR_BUFFERS; ++i) {
            if (cb[i].raw != o.cb[i].raw) {
                why = "cb extent " + std::to_string(i);
                return false;
            }
        }
        if (db.raw != o.db.raw) {
            why = "db extent";
            return false;
        }
        return true;
    }
};

/// The words a stream needs after its end for the extent hints' reads past a packet.
constexpr u32 Tail = 32;

/// Walks the stream regularly and with the fast path; compares. Returns the fast path's share of
/// packets (for the coverage checks).
u64 Compare(const std::vector<u32>& in, CpFastPath::Mode mode, const char* name) {
    std::vector<u32> words = in;
    const size_t size = words.size();
    words.resize(size + Tail, 0);
    const u32* const begin = words.data();
    const u32* const end = begin + size;

    Machine regular;
    for (const u32* at = begin; at < end;) {
        at += regular.Step(at);
    }

    Machine fast;
    u64 fast_packets_before = CpFastPath::Stats().packets.load();
    u64 regular_steps = 0;
    const auto state = fast.State();
    for (const u32* at = begin; at < end;) {
        const u32* next = CpFastPath::Run(state, at, end, mode);
        CHECK(next >= at && next <= end);
        if (next == at) {
            at += fast.Step(at);
            ++regular_steps;
        } else {
            at = next;
        }
    }
    std::string why;
    if (!regular.Same(fast, why)) {
        std::fprintf(stderr, "%s: fast path differs: %s\n", name, why.c_str());
        ++failures;
    }
    (void)fast_packets_before;
    return regular_steps;
}

void TestHandBuilt() {
    Stream s;
    // Padding and NOPs.
    s.Filler().Filler().Packet(PM4ItOpcode::Nop, {0}).Packet(PM4ItOpcode::Nop, {0x12345678, 1, 2});
    s.Packet(PM4ItOpcode::ContextControl, {0x80000000, 0x80000000});
    s.Packet(PM4ItOpcode::PfpSyncMe, {0});
    s.Packet(PM4ItOpcode::AcquireMem, {0, 0, 0, 0, 0, 0});
    // Every register bank; a write across a block boundary.
    s.Set(PM4ItOpcode::SetConfigReg, 0x10, {1, 2, 3});
    s.Set(PM4ItOpcode::SetUconfigReg, 0x1F, {4, 5});
    s.Set(PM4ItOpcode::SetShReg, 0x0C, {6, 7, 8, 9, 10, 11, 12, 13, 14, 15});
    s.Set(PM4ItOpcode::SetContextReg, 0x200, {16});
    // A color target's setup with its extent hint NOP after it (count 0x0e: 14 values).
    {
        std::vector<u32> values(14, 0xAB);
        s.Set(PM4ItOpcode::SetContextReg, 0x318 + 2 * 0xF, values);
        s.Packet(PM4ItOpcode::Nop, {0x00400080}); // the hint: 0xc0001000, then the extent
    }
    // A color target without a hint (another count): its extent is cleared.
    s.Set(PM4ItOpcode::SetContextReg, 0x318 + 5 * 0xF, {1, 2, 3});
    // CMASK with its hint (count 4: 4 values).
    s.Set(PM4ItOpcode::SetContextReg, 0x31F + 1 * 0xF, {1, 2, 3, 4});
    s.Packet(PM4ItOpcode::Nop, {0x00100010});
    // Depth: DB_Z_INFO without the 8-count form clears its extent.
    s.Set(PM4ItOpcode::SetContextReg, 0x010, {7, 7});
    s.Packet(PM4ItOpcode::IndexType, {1});
    s.Packet(PM4ItOpcode::NumInstances, {3});
    s.Packet(PM4ItOpcode::IndexBufferSize, {300});
    // The compute program's SH range: the regular walk's (cs_state).
    s.Set(PM4ItOpcode::SetShReg, 0x204, {1, 2});
    // A marker NOP and a flip: the regular walk's.
    s.Packet(PM4ItOpcode::Nop, {PM4CmdNop::PayloadType::DebugMarkerPush, 0x41414141});
    s.Packet(PM4ItOpcode::Nop, {PM4CmdNop::PayloadType::PatchedFlip, 0});
    // A draw and a CLEAR_STATE in the middle.
    s.Packet(PM4ItOpcode::DrawIndexAuto, {3, 2});
    s.Packet(PM4ItOpcode::ClearState, {0});
    s.Set(PM4ItOpcode::SetContextReg, 0x300, {9, 9, 9});
    s.Packet(PM4ItOpcode::IndexBase, {0x1000, 0});
    s.Set(PM4ItOpcode::SetShReg, 0x4C, {0xDEAD});
    const u64 regular_steps = Compare(s.words, CpFastPath::Mode::On, "hand-built");
    // The compute SH write, two payload NOPs, the draw, CLEAR_STATE and INDEX_BASE.
    CHECK(regular_steps == 6);
    Compare(s.words, CpFastPath::Mode::Verify, "hand-built verify");
}

void TestStops() {
    Machine m;
    const auto state = m.State();
    // A packet cut short at the end of the buffer stays for the regular walk.
    {
        Stream s;
        s.Set(PM4ItOpcode::SetContextReg, 0x200, {1, 2, 3});
        std::vector<u32> words = s.words;
        words.resize(words.size() + Tail);
        const u32* begin = words.data();
        CHECK(CpFastPath::Run(state, begin, begin + 3, CpFastPath::Mode::On) == begin);
        CHECK(CpFastPath::Run(state, begin, begin + 5, CpFastPath::Mode::On) == begin + 5);
    }
    // A type-0 packet, an unknown opcode, a zero-length body (count 0x3FFF).
    {
        const u32 type0 = 0x00010000u;
        const u32 unknown = Type3(PM4ItOpcode::DrawIndex2, 1);
        const u32 zero = 3u << 30 | 0x3FFFu << 16 | u32(PM4ItOpcode::SetContextReg) << 8;
        for (const u32 header : {type0, unknown, zero}) {
            std::vector<u32> words(8, 0);
            words[0] = header;
            CHECK(CpFastPath::Run(state, words.data(), words.data() + 8, CpFastPath::Mode::On) ==
                  words.data());
        }
    }
    // A write past the register file.
    {
        Stream s;
        s.Set(PM4ItOpcode::SetUconfigReg, 0xFFE, {1, 2, 3, 4});
        CHECK(CpFastPath::Run(state, s.words.data(), s.words.data() + s.words.size(),
                              CpFastPath::Mode::On) == s.words.data());
    }
    // Queued commands interrupt a run before its next packet.
    {
        Stream s;
        s.Set(PM4ItOpcode::SetContextReg, 0x200, {1}).Set(PM4ItOpcode::SetContextReg, 0x201, {2});
        std::atomic<u32> commands{1};
        CHECK(CpFastPath::Run(state, s.words.data(), s.words.data() + s.words.size(),
                              CpFastPath::Mode::On, &commands) == s.words.data());
        commands = 0;
        CHECK(CpFastPath::Run(state, s.words.data(), s.words.data() + s.words.size(),
                              CpFastPath::Mode::On, &commands) ==
              s.words.data() + s.words.size());
    }
}

void TestRandom() {
    std::mt19937 rng{12345};
    const auto next = [&] { return u32(rng()); };
    const auto pick = [&](u32 n) { return u32(next() % n); };
    for (int round = 0; round < 300; ++round) {
        Stream s;
        const u32 packets = 50 + pick(400);
        for (u32 p = 0; p < packets; ++p) {
            std::vector<u32> values(1 + pick(pick(8) == 0 ? 40 : 6));
            for (auto& v : values) {
                v = next();
            }
            switch (pick(16)) {
            case 0:
                s.Filler();
                break;
            case 1:
                s.Packet(PM4ItOpcode::Nop, {u32(pick(2) ? next() : 0)});
                break;
            case 2:
                s.Set(PM4ItOpcode::SetConfigReg, pick(0x800), values);
                break;
            case 3:
            case 4:
                s.Set(PM4ItOpcode::SetShReg, pick(0x400), values); // also the compute range
                break;
            case 5:
                s.Set(PM4ItOpcode::SetUconfigReg, pick(0xF00), values);
                break;
            case 6: {
                // A target's setup with its hint, as the game's driver writes it.
                const u32 target = pick(8);
                const u32 count = std::array<u32, 3>{0x0e, 0x0d, 0x0b}[pick(3)];
                std::vector<u32> regs(count);
                for (auto& v : regs) {
                    v = next();
                }
                s.Set(PM4ItOpcode::SetContextReg, 0x318 + target * 0xF, regs);
                s.Packet(PM4ItOpcode::Nop, {u32(next())});
                break;
            }
            case 7:
                s.Set(PM4ItOpcode::SetContextReg, 0x31F + pick(8) * 0xF, {1, 2, 3, 4});
                s.Packet(PM4ItOpcode::Nop, {u32(next())});
                break;
            case 8:
            case 9:
            case 10:
                s.Set(PM4ItOpcode::SetContextReg, 0x20 + pick(0x2F0), values); // below the targets
                break;
            case 11:
                s.Packet(PM4ItOpcode::IndexType, {pick(2)});
                break;
            case 12:
                s.Packet(PM4ItOpcode::NumInstances, {pick(5)});
                break;
            case 13:
                s.Packet(PM4ItOpcode::IndexBufferSize, {next()});
                break;
            case 14:
                s.Packet(PM4ItOpcode::DrawIndexAuto, {pick(1000), 2});
                break;
            default:
                if (pick(8) == 0) {
                    s.Packet(PM4ItOpcode::ClearState, {0});
                } else {
                    s.Packet(PM4ItOpcode::IndexBase, {next() & ~1u, pick(256)});
                }
                break;
            }
        }
        const std::string name = "random " + std::to_string(round);
        Compare(s.words, round % 3 == 0 ? CpFastPath::Mode::Verify : CpFastPath::Mode::On,
                name.c_str());
    }
}

void TestMode() {
    using CpFastPath::Mode;
    CHECK(CpFastPath::ParseMode(nullptr) == Mode::On);
    CHECK(CpFastPath::ParseMode("") == Mode::On);
    CHECK(CpFastPath::ParseMode("1") == Mode::On);
    CHECK(CpFastPath::ParseMode("0") == Mode::Off);
    CHECK(CpFastPath::ParseMode("off") == Mode::Off);
    CHECK(CpFastPath::ParseMode("false") == Mode::Off);
    CHECK(CpFastPath::ParseMode("verify") == Mode::Verify);
}

} // namespace

int main() {
    TestMode();
    TestHandBuilt();
    TestStops();
    TestRandom();
    const auto& stats = CpFastPath::Stats();
    std::printf("verify: %llu register packets compared, %llu mismatches\n",
                (unsigned long long)stats.verified.load(),
                (unsigned long long)stats.mismatches.load());
    CHECK(stats.verified.load() > 1000);
    CHECK(stats.mismatches.load() == 0);
    if (failures) {
        std::printf("cp-fastpath-test: %d failures\n", failures);
        return 1;
    }
    std::printf("cp-fastpath-test: OK\n");
    return 0;
}
