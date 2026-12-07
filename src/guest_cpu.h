/* The CPU that runs the game's x86-64 code: the host CPU on x86-64 (src/runtime_cpu.c), ahead-of-time
 * recompiled native code elsewhere (cpu/, libbbcpu.so: the units of libbbaot.so, nothing else). Guest and host share one address space either way; what
 * differs is how control crosses between them, which goes through these calls:
 *  - host functions handed to the guest (imports) are wrapped by guest_cpu_host_function;
 *  - guest functions called by the host (thread entries, callbacks) go through guest_cpu_call;
 *  - guest register state at a signal is read with guest_cpu_signal_regs. */
#ifndef BB_GUEST_CPU_H
#define BB_GUEST_CPU_H
#include <stddef.h>
#include <stdint.h>
#include <signal.h>
#if defined(__x86_64__)
#define GUEST_CPU_NATIVE 1
#endif
#ifdef __cplusplus
extern "C" {
#endif
#pragma GCC visibility push(default)

/* Guest registers in x86 encoding order. */
enum {
    GUEST_RAX, GUEST_RCX, GUEST_RDX, GUEST_RBX, GUEST_RSP, GUEST_RBP, GUEST_RSI, GUEST_RDI,
    GUEST_R8, GUEST_R9, GUEST_R10, GUEST_R11, GUEST_R12, GUEST_R13, GUEST_R14, GUEST_R15,
    GUEST_GPRS
};
typedef struct { uint64_t gpr[GUEST_GPRS]; uint64_t rip; } GuestRegs;

/* Once, before any other call. `map` allocates memory the guest may hold pointers to (below
 * 1 TiB: the game packs pointers into 40 bits), as runtime_low_map. */
void guest_cpu_init(void *(*map)(size_t size, int prot));
/* Guest code lives in [base, base + size) (the image, import traps). */
void guest_cpu_code(uintptr_t base, size_t size);
/* The game's image: the base of the first guest_cpu_code range (0 before it). Guest addresses
 * minus this are the eboot's own addresses (its ELF vaddrs, as the patch files and the AOT
 * library's units use). The image is mapped where runtime_low_map put it, not at a fixed
 * address. */
uintptr_t guest_cpu_image_base(void);
/* The guest-callable address of host function `fn` (SysV ABI on the guest side, at most 14
 * integer arguments and 8 vector arguments; no structures by value, no va_list). */
uintptr_t guest_cpu_host_function(void *fn);
/* Calls guest function `fn` with `count` integer arguments; returns RAX. On this thread's current
 * guest stack when the host was called by guest code, else on the stack set by
 * guest_cpu_thread_stack (or one allocated for the thread). */
uint64_t guest_cpu_call(uintptr_t fn, unsigned count, const uint64_t *args);
/* guest_cpu_call with floating-point arguments too: `floats` (at most 8) go to xmm0-7 as single-precision scalars, `count` integers
 * (at most 8: six in registers, two on the stack) as for guest_cpu_call. The native (AArch64) build only. */
uint64_t guest_cpu_call_floats(uintptr_t fn, unsigned count, const uint64_t *args, unsigned nfloats, const float *floats);
/* The guest stack of this host thread for calls not nested in guest code: [top - size, top). */
void guest_cpu_thread_stack(void *top, size_t size);
/* Guest GS base (the TCB) of this host thread. */
void guest_cpu_set_gs(void *base);
/* This thread left guest code with longjmp (pthread_exit): nested calls are over. */
void guest_cpu_abandon(void);
/* This host thread is ending: its guest CPU state is released. */
void guest_cpu_thread_end(void);
/* The return address of the guest call that entered the current host function, for diagnostics.
 * `native` is __builtin_return_address(0) of that function (the answer on x86-64 hosts). */
uintptr_t guest_cpu_return_address(uintptr_t native);
/* The guest stack pointer of the innermost guest call into the host on this thread, or 0. */
uintptr_t guest_cpu_stack_pointer(void);
/* The guest registers at a signal. GUEST_CPU_IN_GUEST: the signal interrupted guest code, `regs`
 * as there (always the answer on x86-64 hosts, where host code is not told apart).
 * GUEST_CPU_IN_HOST_CALL: host code called by the guest, `regs` as at that call (rip: the return
 * address into the guest). 0: no guest code below; `regs` holds the host PC and stack pointer. */
enum { GUEST_CPU_IN_GUEST=1, GUEST_CPU_IN_HOST_CALL=2 };
int guest_cpu_signal_regs(const void *ucontext, GuestRegs *regs);
/* The host program counter at a signal. */
uintptr_t guest_cpu_host_pc(const void *ucontext);
/* Faults raised by the guest CPU itself (an unaligned x86 `lock` operation of the recompiled code): handled and to be resumed when 1. */
int guest_cpu_handle_fault(int sig, siginfo_t *info, void *ucontext);
/* Hooks the guest instruction at `address` with a call of `hook`, which sees and edits the registers
 * and must set rip. Only where the native library has a hook slot (guest_cpu_hook_slot, below): no
 * code is ever rewritten, so anywhere else the hook is refused (logged) and 0 is returned.
 * Not available on x86-64 hosts (bbport_guest_hooks.cpp uses int3 there): returns 0. */
typedef void (*GuestHook)(GuestRegs *regs);
int guest_cpu_hook(uintptr_t address, size_t size, GuestHook hook);
/* Native hook slots (ahead-of-time recompiled code only, cpu/guest_cpu_aot.cpp; docs/RECOMP_ABI.md, "Hook slots"). The recompiled units
 * have a slot test at the hook sites the .so was built with (tools/recomp/variants/hooks-*.txt): installing a hook there writes no
 * code, the units call it. The callback sees the registers at the start of the instruction at `address` (rip = address) and returns
 * what the unit does next: GUEST_HOOK_CONTINUE runs the instruction, GUEST_HOOK_JUMP continues at regs->rip (an address the site
 * declares as a resume point is a jump inside the function, any other a jump through the dispatcher), GUEST_HOOK_RETURN: the callback
 * made a `ret` itself (rip = the popped return address, rsp past it). rflags is a constant (the callback cannot change the flags, which
 * survive the call), mxcsr is not written back, ymm is. The callback must leave rbx, rbp and r12-r15 alone when it returns.
 * Returns 1 when the hook was set (no guest_cpu_invalidate needed), 0 (logged) when there is no slot at `address` or the function there
 * has no native code (a patched function without a variant). guest_cpu_hook (above) is the same for a GuestHook. */
typedef struct {
    uint64_t gpr[GUEST_GPRS];
    uint64_t rip;
    uint64_t rflags;
    uint32_t mxcsr, reserved;
    uint8_t ymm[16][32];
} GuestRegsEx;
enum { GUEST_HOOK_CONTINUE = 0, GUEST_HOOK_JUMP = 1, GUEST_HOOK_RETURN = 2 };
typedef uint32_t (*GuestHookEx)(void *context, GuestRegsEx *regs);
int guest_cpu_hook_slot(uintptr_t address, size_t size, GuestHookEx hook, void *context);
/* 1 when guest_cpu_hook_slot / guest_cpu_hook at `address` would use a slot now. */
int guest_cpu_has_hook_slot(uintptr_t address);
/* The hook set by guest_cpu_hook_slot / guest_cpu_hook at `address` is removed (the slot test then runs the instruction as usual). */
void guest_cpu_hook_slot_clear(uintptr_t address);
/* The host wrote guest code in [address, address + size) (a byte patch made while the game runs): the
 * native functions that contain it are re-checked against the library's variants, and one with no
 * variant for the new bytes has no native code (the game stops if it is entered). A no-op on x86-64
 * hosts. Every write of code that may already have run needs this call after it. */
void guest_cpu_invalidate(uintptr_t address, size_t size);
/* 1 when the guest code runs on the host CPU and the thread's own stack (x86-64 hosts): the main thread
 * then enters the game by calling its entry point on a stack of its own; otherwise it enters through guest_cpu_call. */
int guest_cpu_is_native(void);
/* Where the guest CPU gets the game's last panic text from when it has to stop the game (the runtime's runtime_panic_text: one line, 0 when there is
 * none). Optional; a no-op on x86-64 hosts. */
void guest_cpu_set_panic_text(size_t (*get)(char *out, size_t size));
/* The guest's time stamp counter (RDTSC) and its frequency in Hz. */
uint64_t guest_cpu_tsc(void);
uint64_t guest_cpu_tsc_frequency(void);

#pragma GCC visibility pop
#ifdef __cplusplus
}
#endif
#endif
