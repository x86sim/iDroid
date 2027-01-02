// SPDX-License-Identifier: GPL-3.0-or-later

// The host's side of running guest code. Two backends, chosen when ikernel is built:
//
//   native (aarch64 hosts): guest code runs on the host's own cores. A guest `svc #0x80`
//     traps through seccomp (or a userspace trampoline) and reaches the kernel with the
//     guest's registers in the host's own ucontext_t.
//   jit (every other host, x86-64): guest code runs under dynarmic (kernel/jit.cpp). A guest
//     `svc #0x80` leaves the translated code and reaches the kernel with the guest's
//     registers in a guest_ucontext_t laid out as aarch64 Linux's ucontext_t, so every place
//     that reads or writes the guest's registers is the same code under both.
//
// guest_ucontext_t / guest_mcontext_t name the guest's register frame in both builds.
#pragma once
#include <cstdint>
#include <csignal>
#include <ctime>

#if defined(__aarch64__)
#define IDROID_JIT 0
#include <asm/hwcap.h>
#include <asm/sigcontext.h>
#include <sys/auxv.h>
#include <ucontext.h>
namespace idroid {
using guest_ucontext_t = ucontext_t;
using guest_mcontext_t = mcontext_t;
}  // namespace idroid
#else
#define IDROID_JIT 1
#include <signal.h>

// aarch64 Linux's signal frame records (asm/sigcontext.h on that host).
struct _aarch64_ctx {
  uint32_t magic;
  uint32_t size;
};
#define FPSIMD_MAGIC 0x46508001
struct fpsimd_context {
  struct _aarch64_ctx head;
  uint32_t fpsr;
  uint32_t fpcr;
  __uint128_t vregs[32];
};

// aarch64 AT_HWCAP / AT_HWCAP2 bits (asm/hwcap.h on that host): what the guest's processor has.
#define HWCAP_FP (1ul << 0)
#define HWCAP_ASIMD (1ul << 1)
#define HWCAP_EVTSTRM (1ul << 2)
#define HWCAP_AES (1ul << 3)
#define HWCAP_PMULL (1ul << 4)
#define HWCAP_SHA1 (1ul << 5)
#define HWCAP_SHA2 (1ul << 6)
#define HWCAP_CRC32 (1ul << 7)
#define HWCAP_ATOMICS (1ul << 8)
#define HWCAP_FPHP (1ul << 9)
#define HWCAP_ASIMDHP (1ul << 10)
#define HWCAP_CPUID (1ul << 11)
#define HWCAP_ASIMDRDM (1ul << 12)
#define HWCAP_JSCVT (1ul << 13)
#define HWCAP_FCMA (1ul << 14)
#define HWCAP_LRCPC (1ul << 15)
#define HWCAP_DCPOP (1ul << 16)
#define HWCAP_SHA3 (1ul << 17)
#define HWCAP_SM3 (1ul << 18)
#define HWCAP_SM4 (1ul << 19)
#define HWCAP_ASIMDDP (1ul << 20)
#define HWCAP_SHA512 (1ul << 21)
#define HWCAP_SVE (1ul << 22)
#define HWCAP_ASIMDFHM (1ul << 23)
#define HWCAP_DIT (1ul << 24)
#define HWCAP_USCAT (1ul << 25)
#define HWCAP_ILRCPC (1ul << 26)
#define HWCAP_FLAGM (1ul << 27)
#define HWCAP_SSBS (1ul << 28)
#define HWCAP_SB (1ul << 29)
#define HWCAP_PACA (1ul << 30)
#define HWCAP_PACG (1ul << 31)
#define HWCAP2_DCPODP (1ul << 0)
#define HWCAP2_FLAGM2 (1ul << 7)
#define HWCAP2_FRINT (1ul << 8)
#define HWCAP2_I8MM (1ul << 13)
#define HWCAP2_BF16 (1ul << 14)
#define HWCAP2_DGH (1ul << 15)
#define HWCAP2_RNG (1ul << 16)
#define HWCAP2_BTI (1ul << 17)
#define HWCAP2_MTE (1ul << 18)

namespace idroid {
// aarch64 Linux's mcontext_t / ucontext_t, field for field (glibc's sys/ucontext.h there).
struct guest_mcontext_t {
  unsigned long long fault_address;
  unsigned long long regs[31];
  unsigned long long sp;
  unsigned long long pc;
  unsigned long long pstate;
  // (there 4 KB. Only the signal code's records go here, and with this a thread's ThreadHost is one page.)
  alignas(16) unsigned char __reserved[2048];
};
struct guest_ucontext_t {
  unsigned long uc_flags;
  guest_ucontext_t* uc_link;
  stack_t uc_stack;
  sigset_t uc_sigmask;
  alignas(16) guest_mcontext_t uc_mcontext;
};
static_assert(__builtin_offsetof(guest_ucontext_t, uc_mcontext) == 176);
static_assert(__builtin_offsetof(guest_mcontext_t, regs) == 8);
static_assert(__builtin_offsetof(guest_mcontext_t, sp) == 256);
static_assert(__builtin_offsetof(guest_mcontext_t, pc) == 264);
static_assert(__builtin_offsetof(guest_mcontext_t, pstate) == 272);
}  // namespace idroid
#endif

namespace idroid::arch {

#if IDROID_JIT
// The guest's generic timer: 24 MHz, as on Apple's processors, counted from the host's
// monotonic clock, so every process (and the translated code's CNTVCT_EL0 reads) agrees.
inline constexpr uint64_t kJitCounterHz = 24000000;
inline uint64_t cntfrq() { return kJitCounterHz; }
inline uint64_t cntvct() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  const unsigned __int128 ns = static_cast<unsigned __int128>(ts.tv_sec) * 1000000000u + ts.tv_nsec;
  return static_cast<uint64_t>(ns * 3 / 125);
}
// What the translator implements of the architecture (dynarmic's A64 frontend), as aarch64
// Linux would report it: what the guest is told its processor has.
inline unsigned long hwcap() {
  return HWCAP_FP | HWCAP_ASIMD | HWCAP_AES | HWCAP_PMULL | HWCAP_SHA1 | HWCAP_SHA2 | HWCAP_CRC32 |
         HWCAP_ATOMICS | HWCAP_ASIMDRDM | HWCAP_JSCVT | HWCAP_FCMA | HWCAP_LRCPC | HWCAP_DCPOP |
         HWCAP_SHA3 | HWCAP_SHA512 | HWCAP_ASIMDDP | HWCAP_ASIMDFHM | HWCAP_FLAGM | HWCAP_PACA |
         HWCAP_PACG | HWCAP_CPUID;
}
inline unsigned long hwcap2() { return HWCAP2_DCPODP | HWCAP2_FLAGM2 | HWCAP2_FRINT | HWCAP2_I8MM | HWCAP2_BF16; }
#else
inline uint64_t cntfrq() {
  uint64_t f;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
  return f;
}
inline uint64_t cntvct() {
  uint64_t v;
  asm volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
  return v;
}
inline unsigned long hwcap() { return getauxval(AT_HWCAP); }
inline unsigned long hwcap2() { return getauxval(AT_HWCAP2); }
#endif

// A spin-wait hint.
inline void relax() {
#if defined(__aarch64__)
  asm volatile("yield");
#else
  __builtin_ia32_pause();
#endif
}

}  // namespace idroid::arch
