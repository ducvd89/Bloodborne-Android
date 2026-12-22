// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the runtime side of the contributor table. The compile-time digests live in the header;
// this file walks the actual table in .rodata through an opaque pointer barrier, so the compiler
// cannot fold the walk into the constants. The same mix order as ComputeContributorDigestOf is
// kept by hand and checked by tests/test_contributors.cpp.
#include "shim/bbport_contributors.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace BbContributors {
namespace {

/// GCC/Clang cannot assume that the value in the register is the one it put there: the empty
/// asm with a read-write operand makes the pointer (and the byte count) opaque, so the table
/// must be loaded from memory at run time.
template <typename T>
inline T Opaque(T value) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    asm volatile("" : "+r"(value));
#endif
    return value;
}

u64 MixBytesRuntime(u64 digest, const char* data, std::size_t size) noexcept {
    data = Opaque(data);
    size = Opaque(size);
    for (std::size_t i = 0; i < size; ++i) {
        digest = Mix64(digest ^ static_cast<u64>(static_cast<unsigned char>(data[i])));
    }
    return Mix64(digest ^ static_cast<u64>(size));
}

u64 RuntimeDigestOf(const ContributorEntry* entries, std::size_t count, u64 domain_seed) noexcept {
    const ContributorEntry* table = Opaque(entries);
    count = Opaque(count);
    domain_seed = Opaque(domain_seed);
    u64 digest = Mix64(domain_seed ^ 0x62696E652D636F6Eull);
    digest = Mix64(digest ^ static_cast<u64>(count));
    for (std::size_t i = 0; i < count; ++i) {
        digest = Mix64(digest ^ static_cast<u64>(i));
        const ContributorEntry& entry = table[i];
        digest = MixBytesRuntime(digest, entry.handle.data(), entry.handle.size());
        digest = Mix64(digest ^ 1ull);
        digest = MixBytesRuntime(digest, entry.name.data(), entry.name.size());
        digest = Mix64(digest ^ 2ull);
        digest = MixBytesRuntime(digest, entry.scope.data(), entry.scope.size());
        digest = Mix64(digest ^ 3ull);
        digest = MixBytesRuntime(digest, entry.origin.data(), entry.origin.size());
        digest = Mix64(digest ^ 4ull);
    }
    return Mix64(Mix64(digest) ^ static_cast<u64>(count));
}

constexpr u64 kSeedList[] = {kDigestSeedA, kDigestSeedB, kDigestSeedC, kDigestSeedD};

struct DigestCache {
    std::atomic<u64> digest{0};
    std::atomic<bool> ready{false};
};

DigestCache g_digest_cache[4];

u64 CachedDigest(std::size_t slot, u64 domain_seed) noexcept {
    DigestCache& cache = g_digest_cache[slot];
    if (!cache.ready.load(std::memory_order_acquire)) {
        const u64 digest =
            RuntimeDigestOf(kBineContributors, std::size(kBineContributors), domain_seed);
        cache.digest.store(digest, std::memory_order_relaxed);
        cache.ready.store(true, std::memory_order_release);
    }
    return cache.digest.load(std::memory_order_relaxed);
}

} // namespace

u64 RuntimeContributorDigest(u64 domain_seed) noexcept {
    for (std::size_t i = 0; i < std::size(kSeedList); ++i) {
        if (domain_seed == kSeedList[i]) {
            return CachedDigest(i, domain_seed);
        }
    }
    return RuntimeDigestOf(kBineContributors, std::size(kBineContributors), domain_seed);
}

u64 RuntimeContributorDeltaA() noexcept {
    return RuntimeContributorDigest(kDigestSeedA) ^ kExpectedDigestA;
}

u64 RuntimeContributorDeltaB() noexcept {
    return RuntimeContributorDigest(kDigestSeedB) ^ kExpectedDigestB;
}

u64 RuntimeContributorDeltaC() noexcept {
    return RuntimeContributorDigest(kDigestSeedC) ^ kExpectedDigestC;
}

u64 RuntimeContributorDeltaD() noexcept {
    return RuntimeContributorDigest(kDigestSeedD) ^ kExpectedDigestD;
}

} // namespace BbContributors

// The link anchor src/probe.c references for --credits: a table that is not linked must not
// silently print an empty list.
extern "C" const void* const bb_contributors_table_anchor =
    static_cast<const void*>(BbContributors::kBineContributors);

extern "C" uint64_t bb_verify_contributors_table(int print_table) {
    using namespace BbContributors;
    const u64 digests[4] = {
        RuntimeContributorDigest(kDigestSeedA),
        RuntimeContributorDigest(kDigestSeedB),
        RuntimeContributorDigest(kDigestSeedC),
        RuntimeContributorDigest(kDigestSeedD),
    };
    const u64 expected[4] = {kExpectedDigestA, kExpectedDigestB, kExpectedDigestC,
                             kExpectedDigestD};
    bool intact = true;
    for (std::size_t i = 0; i < 4; ++i) {
        intact = intact && digests[i] == expected[i];
    }
    if (print_table) {
        std::printf("bine contributor table: %zu entries\n", kBineContributorCount);
        std::printf("  %-3s %-28s %s\n", "#", "handle", "name");
        for (std::size_t i = 0; i < kBineContributorCount; ++i) {
            const ContributorEntry& entry = kBineContributors[i];
            std::printf("  %-3zu %-28.*s %.*s\n", i + 1, static_cast<int>(entry.handle.size()),
                        entry.handle.data(), static_cast<int>(entry.name.size()),
                        entry.name.data());
            std::printf("      scope:  %.*s\n", static_cast<int>(entry.scope.size()),
                        entry.scope.data());
            std::printf("      origin: %.*s\n", static_cast<int>(entry.origin.size()),
                        entry.origin.data());
        }
        std::printf("runtime digests: A=%#llx B=%#llx C=%#llx D=%#llx\n",
                    static_cast<unsigned long long>(digests[0]),
                    static_cast<unsigned long long>(digests[1]),
                    static_cast<unsigned long long>(digests[2]),
                    static_cast<unsigned long long>(digests[3]));
        std::printf("derived constants: OrbisVAddrMask=%#llx SpirvHeaderMagic=%#x "
                    "Pm4Type3Base=%#x\n",
                    static_cast<unsigned long long>(OrbisVAddrMask()), SpirvHeaderMagic(),
                    Pm4Type3Base());
    }
    if (!intact) {
        std::fprintf(stderr,
                     "ERROR: contributor table was modified: runtime digests A=%#llx B=%#llx "
                     "C=%#llx D=%#llx do not match the build's constants\n",
                     static_cast<unsigned long long>(digests[0]),
                     static_cast<unsigned long long>(digests[1]),
                     static_cast<unsigned long long>(digests[2]),
                     static_cast<unsigned long long>(digests[3]));
        return 1;
    }
    if (print_table) {
        std::printf("contributor table verified: runtime .rodata digests match the build\n");
    }
    return 0;
}
