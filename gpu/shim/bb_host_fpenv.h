// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the host's floating-point environment for host threads and driver calls.
//
// The game's code sets the rounding mode and flush-to-zero in FPCR (cpu/guest_cpu_aot.cpp
// bbr_set_rounding, from its MXCSR). Threads created from a game thread inherit that FPCR: the GPU
// command thread, the pipeline compiler workers and the driver's own threads (made while the device
// is created). The driver's shader compiler then folds constants under flush-to-zero or another
// rounding mode, and the same SPIR-V gives other code than on a thread with the default
// environment. Host threads reset it when they start (Common::SetCurrentThreadName), and calls into
// the driver's compiler run inside HostFpEnv.
//
// Default: round to nearest, no flush-to-zero (FZ and FZ16), no default NaN, IEEE half precision.
// On other architectures than AArch64 this does nothing (the x86-64 PC build keeps MXCSR as it is).

#pragma once

#include <cstdint>

namespace BbFpEnv {

#if defined(__aarch64__)
inline std::uint64_t Read() {
    std::uint64_t v;
    __asm__ volatile("mrs %0, fpcr" : "=r"(v));
    return v;
}
inline void Write(std::uint64_t v) {
    __asm__ volatile("msr fpcr, %0" : : "r"(v));
}
/// FPCR.AHP (26), DN (25), FZ (24), RMode (23:22), FZ16 (19).
inline constexpr std::uint64_t GuestBits = (1ull << 26) | (1ull << 25) | (1ull << 24) |
                                           (3ull << 22) | (1ull << 19);
inline std::uint64_t HostValue(std::uint64_t v) {
    return v & ~GuestBits;
}
/// Puts the calling thread in the host's environment for good (a host thread's start).
inline void ResetThread() {
    const std::uint64_t v = Read();
    if (v & GuestBits) {
        Write(HostValue(v));
    }
}
#else
inline void ResetThread() {}
#endif

/// The host's environment for a scope (a call into the driver from a thread that may have the
/// game's), restored after it.
class HostFpEnv {
public:
#if defined(__aarch64__)
    HostFpEnv() : saved{Read()} {
        if (saved & GuestBits) {
            Write(HostValue(saved));
        }
    }
    ~HostFpEnv() {
        if (saved & GuestBits) {
            Write(saved);
        }
    }

private:
    std::uint64_t saved;
#else
    HostFpEnv() = default;
#endif
public:
    HostFpEnv(const HostFpEnv&) = delete;
    HostFpEnv& operator=(const HostFpEnv&) = delete;
};

} // namespace BbFpEnv
