// SPDX-License-Identifier: GPL-3.0-or-later

// The translator backend: guest arm64 code under dynarmic, on a host of another architecture
// (x86-64). Everything else in the kernel is the same as on an arm64 host; this file stands in
// for entry.S and for the hardware the native build runs guest code on.
//
// One dynarmic Jit per guest thread, made when the thread first enters guest code. Guest memory
// is the host's at the same addresses (fastmem with an identity mapping: the guest's address
// space is the kernel's reservation from vm::reserve_all), so the kernel reads and writes guest
// memory directly, as natively.
//
// A guest thread loops in run_loop():
//   - its registers live in the thread's fast_uc frame (with fast_q, fast_fpsr and fast_fpcr),
//     the one the native fast svc path fills, and are loaded into the Jit before each run and
//     stored back after it;
//   - `svc` ends the run (CallSVC halts the Jit), and the kernel's svc dispatcher runs on the
//     frame (idroid_fast_svc_dispatch: the same call_enter / dispatch / call_leave as natively);
//   - a signal for a thread in translated code halts its Jit: the signal code records it as for
//     a thread inside the kernel, and the safepoint after the run delivers it (or stands still,
//     for a suspend), with the frame as the guest's registers;
//   - an undefined instruction, a breakpoint or a fault the translator cannot resolve ends the
//     run and goes to the same handling the native SIGILL / SIGTRAP / SIGSEGV get.
// idroid_enter_guest_regs / _state (entry.S natively) set the frame and enter the loop, or go
// back to its top when the thread is in it already (exec, from inside a system call).
#include "arch.h"

#if IDROID_JIT

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/config.h>
#include <dynarmic/interface/A64/nan_trap.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <dynarmic/interface/optimization_flags.h>

#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <link.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <time.h>
#include <sys/syscall.h>
#include <malloc.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <dirent.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "avc.h"
#include "block_list.h"
#include "file_trim.h"
#include "isa_compat.h"
#include "loader.h"
#include "jit.h"
#include "gdbstub.h"
#include "prof.h"
#include "jit_cache.h"
#include "log.h"
#include "path.h"
#include "pthread_cancel.h"
#include "signals.h"
#include "stack_trim.h"
#include "trap.h"
#include "vm.h"

namespace Dynarmic::Backend {
bool IsJitCodeAddress(unsigned long host_pc);
}

extern "C" idroid::ThreadHost* idroid_thread_host_for_enter();

// Fault-contained guest word access (entry.S natively): a fault between fault_lo and fault_hi
// resumes at recover, which returns -1.
asm(R"(
    .text
    .p2align 4
    .globl idroid_guest_word_fault_lo
    .globl idroid_guest_word_fault_hi
    .globl idroid_guest_word_recover
    .globl idroid_guest_store32
    .globl idroid_guest_cas32
    .globl idroid_guest_write
    .globl idroid_guest_load_acq
    .globl idroid_guest_store_rel
    .type idroid_guest_write, @function
    .type idroid_guest_load_acq, @function
    .type idroid_guest_store_rel, @function
    .type idroid_guest_store32, @function
    .type idroid_guest_cas32, @function
idroid_guest_word_fault_lo:
idroid_guest_store32:
    movl %esi, (%rdi)
    xorl %eax, %eax
    ret
idroid_guest_write:
    movq %rdx, %rcx
    rep movsb
    xorl %eax, %eax
    ret
# x86-64's plain loads and stores have acquire and release order, aligned or not
idroid_guest_load_acq:
    cmpl $8, %edx
    je 4f
    cmpl $4, %edx
    je 3f
    cmpl $2, %edx
    je 2f
    movzbl (%rdi), %eax
    jmp 5f
2:  movzwl (%rdi), %eax
    jmp 5f
3:  movl (%rdi), %eax
    jmp 5f
4:  movq (%rdi), %rax
5:  movq %rax, (%rsi)
    xorl %eax, %eax
    ret
idroid_guest_store_rel:
    cmpl $8, %edx
    je 4f
    cmpl $4, %edx
    je 3f
    cmpl $2, %edx
    je 2f
    movb %sil, (%rdi)
    jmp 5f
2:  movw %si, (%rdi)
    jmp 5f
3:  movl %esi, (%rdi)
    jmp 5f
4:  movq %rsi, (%rdi)
5:  xorl %eax, %eax
    ret
idroid_guest_cas32:
    movl (%rsi), %eax
    lock cmpxchgl %edx, (%rdi)
idroid_guest_word_fault_hi:
    jne 1f
    movl $1, %eax
    ret
1:  movl %eax, (%rsi)
    xorl %eax, %eax
    ret
idroid_guest_word_recover:
    movl $-1, %eax
    ret
    .section .text.cancel_syscall,"ax",@progbits
    .p2align 4
    .globl idroid_cancel_syscall
    .globl idroid_cancel_syscall_lo
    .globl idroid_cancel_syscall_hi
    .globl idroid_cancel_syscall_eintr
    .type idroid_cancel_syscall, @function
idroid_cancel_syscall:
    movq %rdi, %r11
    movq %rsi, %rax
    movq %rdx, %rdi
    movq %rcx, %rsi
    movq %r8, %rdx
    movq %r9, %r10
    movq 8(%rsp), %r8
    movq 16(%rsp), %r9
    testq %r11, %r11
    jz .Lcs_plain
idroid_cancel_syscall_lo:
    movl (%r11), %ecx
    andl $0x3c, %ecx
    cmpl $0x08, %ecx
    je idroid_cancel_syscall_eintr
    syscall
idroid_cancel_syscall_hi:
    ret
.Lcs_plain:
    syscall
    ret
idroid_cancel_syscall_eintr:
    movq $-4, %rax
    ret
    .size idroid_cancel_syscall, .-idroid_cancel_syscall
    .section .note.GNU-stack,"",@progbits
    .text
)");

// The video decoders' guest callbacks (avc.cpp) as an image of guest code, linked at vm::kAvcImage (CMakeLists.txt).
asm(R"(
    .section .rodata
    .p2align 4
avc_image: .incbin "avc_image.bin"
avc_image_end:
    .text
)");
extern "C" const char avc_image[], avc_image_end[];

namespace idroid::avc {
// The image's data is its last page: `active` is in it.
bool install() {
  void* at = reinterpret_cast<void*>(vm::kAvcImage);
  const size_t len = avc_image_end - avc_image;
  if (mmap(at, vm::kAvcImageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
    return false;
  memcpy(at, avc_image, len);
  memcpy(&entries, at, sizeof entries);
  *entries.active = active;
  return mprotect(at, vm::kAvcImageSize - vm::kPage, PROT_READ | PROT_EXEC) == 0;
}
}  // namespace idroid::avc

namespace idroid::jit {
namespace {

using Dynarmic::HaltReason;
using u64 = uint64_t;
using u32 = uint32_t;

// Data addresses ignore their top byte (TBI), as on Apple's processors.
constexpr u64 kTbi = 0x00ffffffffffffffull;
constexpr HaltReason kHaltSvc = HaltReason::UserDefined1;
constexpr HaltReason kHaltAsync = HaltReason::UserDefined2;
constexpr HaltReason kHaltCode = HaltReason::UserDefined3;
constexpr HaltReason kHaltException = HaltReason::UserDefined4;

enum class Exit : u32 { kNone, kSvc, kException };

// Code invalidations of this process, applied to its translations by the first thread to run
// guest code after them.
constexpr u64 kRing = 4096;
struct Inval {
  u64 lo, len;
};
Inval g_ring[kRing];
std::atomic<u64> g_gen{0};
std::atomic<u64> g_applied{0};
std::atomic<int> g_ring_lock{0};
std::atomic<int> g_apply_lock{0};

// Set while the idle helper drops this process's own translations: a thread about to run translated code waits.
std::atomic<int> g_hold{0};

struct Cpu;
thread_local Cpu* t_cpu __attribute__((tls_model("initial-exec"))) = nullptr;
bool fp16_fallback(Cpu& c, u64 pc, size_t n);
// Every thread's Cpu (for halting them when code changes), under g_cpus_lock.
constexpr int kMaxCpus = 4096;
Cpu* g_cpus[kMaxCpus];
std::atomic<int> g_cpus_lock{0};

struct SpinHold {
  std::atomic<int>& l;
  explicit SpinHold(std::atomic<int>& lock) : l(lock) {
    while (l.exchange(1, std::memory_order_acquire)) arch::relax();
  }
  ~SpinHold() { l.store(0, std::memory_order_release); }
};

Dynarmic::ExclusiveMonitor* monitor() {
  static auto* m = new Dynarmic::ExclusiveMonitor(64);
  return m;
}

std::atomic<size_t> g_next_cpu{0};

thread_local u64 t_code_page __attribute__((tls_model("initial-exec"))) = ~0ull;

// A code word for the translator. The first read of each page checks that it is readable, so a
// branch to unmapped memory is the guest's fault (NoExecuteFault), not the translator's.
std::optional<u32> code_word(u64 a) {
  if (__builtin_expect(gdbstub::has_breakpoints(), 0))
    if (auto w = gdbstub::read_code(a)) return w;
  const u64 p = (a & kTbi) >> 12;
  if (__builtin_expect(p != t_code_page, 0)) {
    u32 w;
    iovec l{&w, 4}, r{reinterpret_cast<void*>(a & kTbi), 4};
    if (process_vm_readv(getpid(), &l, 1, &r, 1, 0) != 4) return std::nullopt;
    t_code_page = p;
    return w;
  }
  u32 w;
  memcpy(&w, reinterpret_cast<const void*>(a & kTbi), 4);
  return w;
}

std::shared_ptr<Dynarmic::A64::Jit::SharedCode> shared_code(const Dynarmic::A64::UserConfig& thread_cfg);

// The translator's levers x86sim's libarm64jit pulls (linux/arm64jit/jit.cpp), with their env overrides there renamed
// (IDROID_JIT_*). Each shapes translated code, so each is in the saved translations' key (set_cache_dir).
struct Levers {
  // RAM 3: no inline address range check; an address with bits 47-63 set faults into the fastmem handler, which
  // calls the callback (drops the top-byte tag)
  bool unchecked = true;
  // Translate 2: a block runs in dynarmic's small interpreter its first N times and is translated after that
  size_t interp = 2;
  // Speed 17: import stubs linked directly to their GOT slot's current target, guarded
  bool stublink = true;
  // An operation that makes a NaN raises SIGFPE, and no code looks for them (as libarm64jit)
  bool nan_traps = true;
  // Perf 14: guest registers kept in host registers across blocks (31: SP)
  Dynarmic::A64::PinnedRegisters pins;
};
const Levers& levers() {
  static const Levers l = [] {
    Levers v;
    auto num = [](const char* n, long d) { const char* e = getenv(n); return e && *e ? atol(e) : d; };
    v.unchecked = num("IDROID_JIT_UNCHECKED", 1) != 0;
    v.interp = static_cast<size_t>(num("IDROID_JIT_INTERP", 2));
    v.stublink = num("IDROID_JIT_STUBLINK", 1) != 0;
    v.nan_traps = num("IDROID_JIT_NAN_TRAPS", 1) != 0 && __builtin_cpu_supports("avx");
    const char* pin = getenv("IDROID_JIT_PIN");
    if (!pin) pin = "31,0,8,19,1,30,20,29,9,10";  // as libarm64jit
    for (const char* q = pin; *q;) {
      v.pins.Add(atoi(q));
      while (*q && *q != ',') q++;
      if (*q == ',') q++;
    }
    return v;
  }();
  return l;
}

// Saved translations (jit_cache.h)
bool g_cache_on = false;
char g_cache_dir[4096];
u64 g_cache_lo = 0, g_cache_hi = 0;
uint8_t g_cache_uuid[16];
u64 g_cache_key = 0;
// dyld's text, which the image covers as well: every program starts in it, always at the same address, and has unmapped it
// some milliseconds later. Each process translated its 2000 blocks for itself (0.5 MB with their records). g_dyld_hi is 0
// without an image; what is mapped there that holds no code, or dyld's text again, drops nothing (note_mapping).
constexpr u64 kDyldLo = loader::kDyldAt;
u64 g_dyld_hi = 0, g_dyld_entry = 0;
bool g_dyld_mapping = false;  // now (DyldTextMapping)
u64 image_lo() { return g_dyld_hi ? std::min(kDyldLo, g_cache_lo) : g_cache_lo; }
thread_local u32 t_svcs __attribute__((tls_model("initial-exec"))) = 0;
void cache_tick();
void idle_helper_check();
void live_tick();
void jit_stats();

// A slot of the shared cache's import tables that is bound to code of the cache, for link_import_stubs: the stub that
// jumps through it is linked to that code, and compares the slot each time. Without it every call from one library to
// another went through the table of all blocks.
std::optional<u64> bound_slot(u64 a) {
  if (!g_cache_hi || a < g_cache_lo || a + 8 > g_cache_hi || (a & 7)) return std::nullopt;
  u64 v = 0;
  iovec l{&v, sizeof v}, r{reinterpret_cast<void*>(a), sizeof v};
  if (process_vm_readv(getpid(), &l, 1, &r, 1, 0) != static_cast<ssize_t>(sizeof v)) return std::nullopt;
  if (v < g_cache_lo || v >= g_cache_hi) return std::nullopt;
  return v;
}

struct Cpu final : Dynarmic::A64::UserCallbacks {
  Dynarmic::A64::UserConfig cfg;
  std::unique_ptr<Dynarmic::A64::Jit> jit;
  ThreadHost* th = nullptr;
  u64 tpidr = 0, tpidrro = 0;
  volatile sig_atomic_t in_run = 0;  // inside Jit::Run
  volatile sig_atomic_t in_access = 0;  // in a memory callback (a fault there is the guest's)
  Exit exit = Exit::kNone;
  uint32_t exc_swi = 0;
  int exc_sig = 0, exc_code = 0;
  gdbstub::ThreadState dbg;
  u64 exc_addr = 0;
  u64 seen_gen = 0;
  bool looping = false;
  sigjmp_buf top;
  int slot = -1;

  Cpu() {
    Dynarmic::A64::UserConfig& c = cfg;
    c.callbacks = this;
    c.processor_id = g_next_cpu++ % 64;
    c.global_monitor = monitor();
    // Guest address == host address. The reservation is below 2^47.
    c.fastmem_pointer = 0;
    c.fastmem_address_space_bits = 47;
    c.silently_mirror_fastmem = false;
    c.fastmem_exclusive_access = true;
    c.fastmem_unchecked = levers().unchecked;
    c.interpret_threshold = levers().interp;
    c.link_import_stubs = levers().stublink;
    c.pinned_regs = levers().pins;
    c.nan_traps = levers().nan_traps;
    // A fault in translated code goes to the kernel's fault handling first; one it does not
    // resolve is the guest's. Either way the access itself is retried or ends the process,
    // so the block keeps its fast path.
    c.recompile_on_fastmem_failure = false;
    c.recompile_on_exclusive_fastmem_failure = false;
    c.enable_cycle_counting = false;
    c.wall_clock_cntpct = true;
    c.cntfrq_el0 = static_cast<u32>(arch::cntfrq());
    c.tpidr_el0 = &tpidr;
    c.tpidrro_el0 = &tpidrro;
    // LDXR/STXR as compare-and-swap against the value read (QEMU's user-mode semantics),
    // without dynarmic's process-wide monitor (a spinlock a fork could leave held).
    c.unsafe_optimizations = true;
    c.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
    // As the kernel runs arm64e code natively: the address keys off (every PAC* leaves the
    // pointer as it is, every AUT* passes, the authenticated branches and loads are their plain
    // forms), PACGA keyed with the kernel's own key (isa_compat.cpp, the same in every process).
    c.ptrauth_address_keys_disabled = true;
    c.ptrauth_address_layout = Dynarmic::A64::PAuthAddressLayout{47, false, true};
    std::array<u64, 2> key;
    memcpy(key.data(), isa_compat::generic_key(), sizeof key);
    c.ptrauth_generic_key = key;
    jit = std::make_unique<Dynarmic::A64::Jit>(c, shared_code(c));
    SpinHold h(g_cpus_lock);
    for (int i = 0; i < kMaxCpus; ++i)
      if (!g_cpus[i]) {
        g_cpus[i] = this;
        slot = i;
        break;
      }
    dbg.tid = static_cast<int>(gettid());
    dbg.in_run = &in_run;
    dbg.cpu = this;
    dbg.halt = [](void* p) {
      auto* self = static_cast<Cpu*>(p);
      if (self->in_run) self->jit->HaltExecution(kHaltAsync);
    };
    dbg.step = [](void* p) {
      auto* self = static_cast<Cpu*>(p);
      self->sync_code();
      self->load();
      const u64 pc = self->jit->GetPC();
      gdbstub::set_step_skip(pc);
      self->in_run = 1;
      self->jit->Step();
      self->in_run = 0;
      gdbstub::set_step_skip(0);
      self->store();
      invalidate(pc, 4);
    };
    gdbstub::register_thread(&dbg);
  }
  ~Cpu() override {
    gdbstub::unregister_thread(&dbg);
    SpinHold h(g_cpus_lock);
    if (slot >= 0 && g_cpus[slot] == this) g_cpus[slot] = nullptr;
  }

  template <typename T>
  T rd(u64 a) {
    in_access = 1;
    T v;
    memcpy(&v, reinterpret_cast<const void*>(a & kTbi), sizeof v);
    in_access = 0;
    return v;
  }
  template <typename T>
  void wr(u64 a, T v) {
    in_access = 1;
    memcpy(reinterpret_cast<void*>(a & kTbi), &v, sizeof v);
    in_access = 0;
  }
  template <typename T>
  bool cas(u64 a, T v, T expected) {
    in_access = 1;
    const bool ok = __atomic_compare_exchange_n(reinterpret_cast<T*>(a & kTbi), &expected, v, false,
                                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    in_access = 0;
    return ok;
  }

  std::optional<u32> MemoryReadCode(u64 a) override {
    stack_trim::t_deep = true;  // only a translation reads code
    return code_word(a);
  }
  uint8_t MemoryRead8(u64 a) override { return rd<uint8_t>(a); }
  uint16_t MemoryRead16(u64 a) override { return rd<uint16_t>(a); }
  u32 MemoryRead32(u64 a) override { return rd<u32>(a); }
  u64 MemoryRead64(u64 a) override { return rd<u64>(a); }
  std::optional<u64> MemoryReadConstant64(u64 a) override { return bound_slot(a); }
  Dynarmic::A64::Vector MemoryRead128(u64 a) override { return rd<Dynarmic::A64::Vector>(a); }
  void MemoryWrite8(u64 a, uint8_t v) override { wr(a, v); }
  void MemoryWrite16(u64 a, uint16_t v) override { wr(a, v); }
  void MemoryWrite32(u64 a, u32 v) override { wr(a, v); }
  void MemoryWrite64(u64 a, u64 v) override { wr(a, v); }
  void MemoryWrite128(u64 a, Dynarmic::A64::Vector v) override { wr(a, v); }
  bool MemoryWriteExclusive8(u64 a, uint8_t v, uint8_t e) override { return cas(a, v, e); }
  bool MemoryWriteExclusive16(u64 a, uint16_t v, uint16_t e) override { return cas(a, v, e); }
  bool MemoryWriteExclusive32(u64 a, u32 v, u32 e) override { return cas(a, v, e); }
  bool MemoryWriteExclusive64(u64 a, u64 v, u64 e) override { return cas(a, v, e); }
  bool MemoryWriteExclusive128(u64 a, Dynarmic::A64::Vector v, Dynarmic::A64::Vector e) override {
    unsigned __int128 ev = (static_cast<unsigned __int128>(e[1]) << 64) | e[0];
    unsigned __int128 nv = (static_cast<unsigned __int128>(v[1]) << 64) | v[0];
    return cas(a, nv, ev);
  }

  void stop(Exit why, HaltReason hr) {
    exit = why;
    jit->HaltExecution(hr);
  }

  // An instruction the translator leaves to its interpreter: the kernel's software forms
  // (isa_compat.cpp, Apple's system registers) take it, as natively they take its SIGILL.
  void InterpreterFallback(u64 pc, size_t n) override {
    // FEAT_FP16 vector arithmetic, FJCVTZS, FRINTTS (jit_fp16.cpp): executed here, and on.
    if (fp16_fallback(*this, pc, n)) return;
    jit->SetPC(pc);
    exc_sig = SIGILL;
    exc_code = ILL_ILLOPC;
    exc_addr = pc;
    stop(Exit::kException, kHaltException);
  }
  void CallSVC(u32 swi) override { exc_swi = swi; stop(Exit::kSvc, kHaltSvc); }
  void ExceptionRaised(u64 pc, Dynarmic::A64::Exception e) override {
    using E = Dynarmic::A64::Exception;
    jit->SetPC(pc);
    exc_addr = pc;
    switch (e) {
      case E::Breakpoint:
        exc_sig = SIGTRAP;
        exc_code = TRAP_BRKPT;
        break;
      case E::NoExecuteFault:
        exc_sig = SIGSEGV;
        exc_code = SEGV_ACCERR;
        break;
      case E::WaitForInterrupt:
      case E::WaitForEvent:
      case E::SendEvent:
      case E::SendEventLocal:
      case E::Yield:
        jit->SetPC(pc + 4);
        return;
      default:
        // An encoding the decoder does not know: the software forms may.
        if (fp16_fallback(*this, pc, 1)) return;
        exc_sig = SIGILL;
        exc_code = ILL_ILLOPC;
        break;
    }
    stop(Exit::kException, kHaltException);
  }
  // The guest's IC IVAU / IALLU after it wrote instructions (JavaScriptCore's JIT writes, patches and reuses
  // executable memory, then runs it at once on the same thread). Dropped from the shared translations now, as x86sim's
  // libarm64jit does: dynarmic's shared path unlinks the blocks under the shared lock and bumps the generation every
  // thread's return predictions check, so the next dispatch here or on any thread translates the new code. Queued for
  // the next run (invalidate()), they missed the thread that wrote the code: it went on in the same run and ran the
  // old translation of the new code (WebContent's faults in JIT code on apple.com).
  void InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op, u64 value) override {
    if (op == Dynarmic::A64::InstructionCacheOperation::InvalidateByVAToPoU) {
      jit->InvalidateCacheRange(value & kTbi & ~63ull, 64);
    } else {
      jit->ClearCache();
    }
  }
  void AddTicks(u64) override {}
  u64 GetTicksRemaining() override { return ~0ull; }
  u64 GetCNTPCT() override { return arch::cntvct(); }

  // The guest's registers: the thread's fast_uc frame (and fast_q, fast_fpsr, fast_fpcr).
  void load() {
    auto& m = th->fast_uc.uc_mcontext;
    std::array<u64, 31> r;
    memcpy(r.data(), m.regs, sizeof r);
    jit->SetRegisters(r);
    jit->SetSP(m.sp);
    jit->SetPC(m.pc);
    jit->SetPstate(static_cast<u32>(m.pstate) & 0xf0000000u);
    std::array<Dynarmic::A64::Vector, 32> v;
    memcpy(v.data(), th->fast_q, sizeof v);
    jit->SetVectors(v);
    jit->SetFpcr(th->fast_fpcr);
    jit->SetFpsr(th->fast_fpsr);
    // As natively: TPIDR_EL0 is the thread's block (the loader's TSD stubs read th->tsd
    // through it; the guest's own reads of it were rewritten to zero), and the guest's thread
    // pointer is x18, which its TPIDRRO_EL0 reads were rewritten to.
    tpidr = reinterpret_cast<u64>(th);
    tpidrro = th->tsd;
  }
  void store() {
    auto& m = th->fast_uc.uc_mcontext;
    const auto r = jit->GetRegisters();
    memcpy(m.regs, r.data(), sizeof r);
    m.sp = jit->GetSP();
    m.pc = jit->GetPC();
    m.pstate = jit->GetPstate() & 0xf0000000u;
    const auto v = jit->GetVectors();
    memcpy(th->fast_q, v.data(), sizeof v);
    th->fast_fpcr = jit->GetFpcr();
    th->fast_fpsr = jit->GetFpsr();
  }

  // The invalidations since they were last applied (to the shared translations, once).
  void sync_code() {
    if (g_gen.load(std::memory_order_acquire) == g_applied.load(std::memory_order_acquire)) return;
    SpinHold h(g_apply_lock);
    const u64 gen = g_gen.load(std::memory_order_acquire);
    const u64 from = g_applied.load(std::memory_order_relaxed);
    if (gen - from > kRing / 2) {
      jit->ClearCache();
    } else {
      for (u64 g = from; g < gen; ++g) {
        const Inval e = g_ring[g % kRing];
        if (!e.len) {
          jit->ClearCache();
          break;
        }
        jit->InvalidateCacheRange(e.lo, e.len);
      }
    }
    g_applied.store(gen, std::memory_order_release);
  }

  [[noreturn]] void run_loop() {
    sigsetjmp(top, 0);
    looping = true;
    guest_ucontext_t* uc = &th->fast_uc;
    dbg.th = th;
    for (;;) {
      if (__builtin_expect(gdbstub::pending_or_active(), 0)) gdbstub::point(&dbg);
      sync_code();
      load();
      exit = Exit::kNone;
      in_run = 1;
      std::atomic_thread_fence(std::memory_order_seq_cst);
      if (__builtin_expect(g_hold.load(std::memory_order_seq_cst), 0)) {
        in_run = 0;
        while (g_hold.load(std::memory_order_acquire)) arch::relax();
        continue;  // from the top: the dropped code's invalidations are this thread's to see
      }
      jit->Run();
      in_run = 0;
      store();
      switch (exit) {
        case Exit::kSvc:
          if (__builtin_expect(exc_swi == gdbstub::kDbgSvc, 0)) {
            gdbstub::on_breakpoint(&dbg, uc->uc_mcontext.pc - 4);
            continue;
          }
          if (__builtin_expect(++t_svcs % 512 == 0, 0)) {
            idle_helper_check();
            if (g_cache_on) {
              cache_tick();
              live_tick();
              jit_stats();
            }
          }
          idroid_fast_svc_dispatch(th, uc);
          continue;
        case Exit::kException:
          if (__builtin_expect(gdbstub::active(), 0))
            gdbstub::on_exception(&dbg, exc_sig, 1, static_cast<uint64_t>(exc_code), exc_addr);
          idroid_jit_exception(exc_sig, exc_code, exc_addr, uc);
          break;
        case Exit::kNone:
          break;
      }
      idroid_jit_safepoint(th, uc);
    }
  }
};

// The callbacks translated code calls: shared by every thread of the process (translations are),
// so they go on to the calling thread's Cpu.
struct Forward final : Dynarmic::A64::UserCallbacks {
  static Cpu& T() { return *t_cpu; }
  std::optional<u32> MemoryReadCode(u64 a) override {
    stack_trim::t_deep = true;  // only a translation reads code
    return code_word(a);
  }
  uint8_t MemoryRead8(u64 a) override { return T().MemoryRead8(a); }
  uint16_t MemoryRead16(u64 a) override { return T().MemoryRead16(a); }
  u32 MemoryRead32(u64 a) override { return T().MemoryRead32(a); }
  u64 MemoryRead64(u64 a) override { return T().MemoryRead64(a); }
  std::optional<u64> MemoryReadConstant64(u64 a) override { return bound_slot(a); }
  Dynarmic::A64::Vector MemoryRead128(u64 a) override { return T().MemoryRead128(a); }
  void MemoryWrite8(u64 a, uint8_t v) override { T().MemoryWrite8(a, v); }
  void MemoryWrite16(u64 a, uint16_t v) override { T().MemoryWrite16(a, v); }
  void MemoryWrite32(u64 a, u32 v) override { T().MemoryWrite32(a, v); }
  void MemoryWrite64(u64 a, u64 v) override { T().MemoryWrite64(a, v); }
  void MemoryWrite128(u64 a, Dynarmic::A64::Vector v) override { T().MemoryWrite128(a, v); }
  bool MemoryWriteExclusive8(u64 a, uint8_t v, uint8_t e) override { return T().MemoryWriteExclusive8(a, v, e); }
  bool MemoryWriteExclusive16(u64 a, uint16_t v, uint16_t e) override { return T().MemoryWriteExclusive16(a, v, e); }
  bool MemoryWriteExclusive32(u64 a, u32 v, u32 e) override { return T().MemoryWriteExclusive32(a, v, e); }
  bool MemoryWriteExclusive64(u64 a, u64 v, u64 e) override { return T().MemoryWriteExclusive64(a, v, e); }
  bool MemoryWriteExclusive128(u64 a, Dynarmic::A64::Vector v, Dynarmic::A64::Vector e) override {
    return T().MemoryWriteExclusive128(a, v, e);
  }
  void InterpreterFallback(u64 pc, size_t n) override { T().InterpreterFallback(pc, n); }
  void CallSVC(u32 swi) override { T().CallSVC(swi); }
  void ExceptionRaised(u64 pc, Dynarmic::A64::Exception e) override { T().ExceptionRaised(pc, e); }
  void InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op, u64 value) override {
    T().InstructionCacheOperationRaised(op, value);
  }
  void AddTicks(u64) override {}
  u64 GetTicksRemaining() override { return ~0ull; }
  u64 GetCNTPCT() override { return arch::cntvct(); }
};

// The process's translations, shared by its threads. A forked child keeps them (it has the same
// memory); an exec drops what is not the shared cache's (note_mapping), whose code is the same
// in every program.
Dynarmic::A64::Jit::SharedCode* g_shared;
Dynarmic::A64::UserConfig g_shared_cfg;
std::shared_ptr<Dynarmic::A64::Jit::SharedCode> shared_code(const Dynarmic::A64::UserConfig& thread_cfg) {
  static std::shared_ptr<Dynarmic::A64::Jit::SharedCode> code = [&] {
    Dynarmic::A64::UserConfig c = thread_cfg;
    c.callbacks = new Forward;
    c.shared_translations = true;
    c.tpidr_el0 = nullptr;
    c.tpidrro_el0 = nullptr;
    // Reserved address space; what is translated is what is used.
    c.code_cache_size = static_cast<size_t>(1536) << 20;
    // 16K entries (256 KB) instead of dynarmic's 256K: its hash spreads the lookups over the whole table, so a daemon that
    // runs a few thousand blocks has every page of it, ~100 processes in a phone. Opening eight apps took the same CPU
    // with 64K entries (IDROID_JIT_FD_ENTRIES overrides)
    {
      const char* e = getenv("IDROID_JIT_FD_ENTRIES");
      Dynarmic::A64::Jit::SetFastDispatchEntries(e ? strtoul(e, nullptr, 0) : 0x4000);
    }
    auto sc = Dynarmic::A64::Jit::MakeSharedCode(c);
    g_shared = sc.get();
    g_shared_cfg = c;
    return sc;
  }();
  return code;
}

bool fp16_fallback(Cpu& c, u64 pc, size_t n) {
  GuestThread g{c.jit.get()};
  u64 at = pc;
  for (size_t k = 0; k < n; ++k) {
    const auto w = code_word(at);
    if (!w || !fp16_interpret(g, *w)) break;
    at += 4;
  }
  if (at == pc) return false;
  c.jit->SetPC(at);
  return true;
}

thread_local struct Owner {
  ~Owner() {
    Cpu* c = t_cpu;
    t_cpu = nullptr;
    delete c;
  }
} t_owner;

[[noreturn]] void enter(ThreadHost* th) {
  Cpu* c = t_cpu;
  if (c && c->looping) {
    c->th = th;
    siglongjmp(c->top, 1);
  }
  if (!c) {
    (void)&t_owner;
    c = new Cpu();
    t_cpu = c;
  }
  c->th = th;
  c->run_loop();
}

struct sigaction g_dynarmic_segv, g_dynarmic_bus;
thread_local int t_chained __attribute__((tls_model("initial-exec"))) = 0;
// The translated block the last fault in translated code was in (its guest pc), 0 if none.
thread_local u64 t_fault_block __attribute__((tls_model("initial-exec"))) = 0;

// A fault in a memory callback, or one translated code cannot have resolved: the guest's.
[[noreturn]] void guest_fault(Cpu* c, int sig, siginfo_t* si) {
  c->in_access = 0;
  c->in_run = 0;
  c->store();
  // The exact instruction is not known inside a block: the report has the block's pc.
  if (t_fault_block) {
    logf("ikernel: guest fault at %#llx in the translated block at %#llx",
         (unsigned long long)reinterpret_cast<u64>(si->si_addr), (unsigned long long)t_fault_block);
    c->th->fast_uc.uc_mcontext.pc = t_fault_block;
  }
  idroid_jit_exception(sig, 0, reinterpret_cast<u64>(si->si_addr), &c->th->fast_uc);
  logf("ikernel: guest fault in translated code could not be resumed");
  trap::guest_crashed(sig);
}

[[noreturn]] void host_fault(int sig, siginfo_t* si, ucontext_t* hc) {
  const auto& g = hc->uc_mcontext.gregs;
  logf("ikernel: host fault signal %d code %d rip %#llx addr %#llx rsp %#llx", sig, si->si_code,
       (unsigned long long)g[REG_RIP], (unsigned long long)reinterpret_cast<u64>(si->si_addr),
       (unsigned long long)g[REG_RSP]);
  u64 fp = g[REG_RBP];
  for (int i = 0; i < 16 && fp && !(fp & 7); ++i) {
    u64 f[2];
    iovec l{f, 16}, r{reinterpret_cast<void*>(fp), 16};
    if (process_vm_readv(getpid(), &l, 1, &r, 1, 0) != 16) break;
    logf("  host frame %d %#llx", i, (unsigned long long)f[1]);
    if (f[0] <= fp) break;
    fp = f[0];
  }
  if (Cpu* c = t_cpu) {
    logf("  guest pc %#llx lr %#llx sp %#llx (in run %d, in access %d)", (unsigned long long)c->jit->GetPC(),
         (unsigned long long)c->jit->GetRegister(30), (unsigned long long)c->jit->GetSP(), (int)c->in_run,
         (int)c->in_access);
  }
  signal(sig, SIG_DFL);
  sigset_t s;
  sigemptyset(&s);
  sigaddset(&s, sig);
  pthread_sigmask(SIG_UNBLOCK, &s, nullptr);
  raise(sig);
  _exit(128 + sig);
}

}  // namespace

void invalidate(uint64_t addr, uint64_t len) {
  {
    SpinHold h(g_ring_lock);
    const u64 g = g_gen.load(std::memory_order_relaxed);
    g_ring[g % kRing] = {addr, len};
    g_gen.store(g + 1, std::memory_order_release);
  }
  // Code written in place (or an exec): threads in translated code leave it now.
  SpinHold h(g_cpus_lock);
  for (Cpu* c : g_cpus)
    if (c && c != t_cpu && c->in_run) c->jit->HaltExecution(kHaltCode);
}

namespace {
// The translations' file: DIR/<UUID>-<key>.bin
void cache_path(char* out, size_t n, const char* suffix) {
  char hex[33];
  for (int i = 0; i < 16; ++i) snprintf(hex + 2 * i, 3, "%02x", g_cache_uuid[i]);
  snprintf(out, n, "%s/%s-%016llx%s", g_cache_dir, hex, (unsigned long long)g_cache_key, suffix);
}

std::atomic<int> g_saves{0};
bool g_image_loaded = false;
std::atomic<u64> g_save_at{0};
std::atomic<int> g_saving{0};

u64 coarse_now_s() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
  return static_cast<u64>(ts.tv_sec);
}

// Gives the new file `tmp` the name `path` once its content is on disk. A file of translations gets its full size first: after a
// crash of the host it could be there with zeros, which the next boot would run as code.
bool publish(const char* tmp, const char* path) {
  const int fd = open(tmp, O_RDONLY | O_CLOEXEC);
  const bool synced = fd >= 0 && fdatasync(fd) == 0;
  if (fd >= 0) close(fd);
  return synced && rename(tmp, path) == 0;
}

void cache_save() {
  char path[4200], tmp[4300];
  cache_path(path, sizeof path, ".bin");
  snprintf(tmp, sizeof tmp, "%s.tmp.%d", path, getpid());
  timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  const size_t bytes =
      Dynarmic::A64::Jit::SavePersistentCache(*g_shared, tmp, g_cache_uuid, g_cache_key, g_cache_lo, g_cache_hi);
  clock_gettime(CLOCK_MONOTONIC, &t1);
  if (!bytes || !publish(tmp, path)) {
    unlink(tmp);
    logf("jit cache: nothing saved to %s", path);
    return;
  }
  logf("jit cache: saved %.1f MB to %s (%.0f ms)", bytes / 1048576.0, path,
       (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
}
}  // namespace

namespace {
// The shared image as the union of what every process runs (IDROID_JIT_UNION=1: on). The image the trainer saves
// holds the shared cache's code SpringBoard ran; every other process translated the rest of the shared cache code it
// runs itself, each its own copy, code and metadata in its anonymous memory (about three quarters of a daemon's own
// blocks are in the shared cache's range). So:
//   - every process writes the descriptors of the blocks it translated itself in the shared cache's range to
//     <image>.live/<name>.<pid> once a minute while they grow (live_tick);
//   - the trainer, on a boot that loaded the image, reads them 3 min after its start and every 10 min after: when they
//     add at least IDROID_JIT_UNION_MIN blocks (a fiftieth of the image's, 4000 or more), a native thread of its own (nice 10) translates
//     the image's blocks and theirs in a translator of its own and writes the union as the image, for the next boot
//     (a running process keeps the file it mapped); the files it read go.
bool union_on() {
  static const bool on = getenv("IDROID_JIT_UNION") && atoi(getenv("IDROID_JIT_UNION")) == 1;
  return on;
}

void live_tick() {
  static u64 next = 0;
  static size_t last = 0;
  if (!union_on() || !g_shared || !g_cache_hi) return;
  const u64 now = coarse_now_s();
  if (now < next) return;
  next = now + 60;
  const std::vector<u64> d = Dynarmic::A64::Jit::GetDynamicDescriptors(*g_shared, g_cache_lo, g_cache_hi);
  if (d.size() < 64 || d.size() == last) return;
  last = d.size();
  char dir[4300], path[4400], tmp[4500], name[17] = {};
  cache_path(dir, sizeof dir, ".live");
  mkdir(dir, 0755);
  prctl(PR_GET_NAME, name);
  for (char* p = name; *p; ++p)
    if (*p == '/' || *p == ' ') *p = '_';
  snprintf(path, sizeof path, "%s/%s.%d", dir, name, getpid());
  snprintf(tmp, sizeof tmp, "%s.tmp", path);
  FILE* f = fopen(tmp, "wb");
  if (!f) return;
  const bool ok = fwrite(d.data(), sizeof(u64), d.size(), f) == d.size();
  if (fclose(f) != 0 || !ok || rename(tmp, path) != 0) unlink(tmp);
}

// The translator the union is made in: it reads code and, as a running process's translator does, the memory a block's
// translation depends on (an import stub's GOT slot, which link_import_stubs links the stub to), from this process's
// memory, which holds the shared cache as every process does; an unreadable word reads as 0.
template <typename T>
T build_read(u64 a) {
  T v{};
  iovec l{&v, sizeof v}, r{reinterpret_cast<void*>(a & kTbi), sizeof v};
  if (process_vm_readv(getpid(), &l, 1, &r, 1, 0) != static_cast<ssize_t>(sizeof v)) return T{};
  return v;
}
struct BuildCallbacks final : Dynarmic::A64::UserCallbacks {
  const uint8_t* dyld = nullptr;  // its kept text: what is at its address now may be anything
  std::optional<u32> MemoryReadCode(u64 a) override {
    stack_trim::t_deep = true;  // only a translation reads code
    if (const u64 at = (a & kTbi) - kDyldLo; at < g_dyld_hi - kDyldLo && g_dyld_hi) {
      u32 w;
      memcpy(&w, dyld + at, sizeof w);
      return w;
    }
    return code_word(a);
  }
  uint8_t MemoryRead8(u64 a) override { return build_read<uint8_t>(a); }
  uint16_t MemoryRead16(u64 a) override { return build_read<uint16_t>(a); }
  u32 MemoryRead32(u64 a) override { return build_read<u32>(a); }
  u64 MemoryRead64(u64 a) override { return build_read<u64>(a); }
  std::optional<u64> MemoryReadConstant64(u64 a) override { return bound_slot(a); }
  Dynarmic::A64::Vector MemoryRead128(u64 a) override { return build_read<Dynarmic::A64::Vector>(a); }
  void MemoryWrite8(u64, uint8_t) override {}
  void MemoryWrite16(u64, uint16_t) override {}
  void MemoryWrite32(u64, u32) override {}
  void MemoryWrite64(u64, u64) override {}
  void MemoryWrite128(u64, Dynarmic::A64::Vector) override {}
  void InterpreterFallback(u64, size_t) override {}
  void CallSVC(u32) override {}
  void ExceptionRaised(u64, Dynarmic::A64::Exception) override {}
  void AddTicks(u64) override {}
  u64 GetTicksRemaining() override { return ~0ull; }
  u64 GetCNTPCT() override { return arch::cntvct(); }
};

// Translates `order`'s blocks in a translator of its own and puts them in place as the image: its size, 0 for none.
size_t build_image(std::vector<u64> order, const char* image) {
  Dynarmic::A64::UserConfig cfg = g_shared_cfg;
  // In ikernel's own memory: the prelude's thunks load this address, and a thread's heap (above 4 GB) takes a longer
  // instruction than a process's callbacks (the main heap) do; an image with a prelude of another size is refused.
  alignas(BuildCallbacks) static char callbacks[sizeof(BuildCallbacks)];
  auto* read = new (callbacks) BuildCallbacks;
  cfg.callbacks = read;
  u64 dyld_size = 0;
  const void* dyld = loader::kept_dyld_text(&dyld_size);
  read->dyld = static_cast<const uint8_t*>(dyld);
  struct Unmap {
    const void* p;
    u64 n;
    ~Unmap() {
      if (p) munmap(const_cast<void*>(p), n);
    }
  } unmap{dyld, dyld_size};
  std::erase_if(order, [&](u64 d) {  // (an older image's blocks: with dyld's, which are found anew below)
    const u64 pc = d & block_list::kPc;
    return pc < g_cache_lo || pc >= g_cache_hi;
  });
  cfg.only_translates = true;
  auto sc = Dynarmic::A64::Jit::MakeSharedCode(cfg);
  Dynarmic::A64::Jit jit(cfg, sc);
  // After a block comes the one it goes on to (the last successor), which then starts where the jump to it was
  std::vector<u64> wanted = order;
  std::sort(wanted.begin(), wanted.end());
  std::vector<u64> next;
  for (u64 d : order)
    while (next.clear(), jit.PretranslateCollect(d, next) && !next.empty() && std::binary_search(wanted.begin(), wanted.end(), next.back())) d = next.back();
  // dyld needs no list: from its entry and the start of each function (pacibsp) wherever branches and returns lead
  if (dyld && g_dyld_hi == kDyldLo + dyld_size) {
    std::vector<u64> todo{g_dyld_entry};
    for (u64 at = 0; at < dyld_size; at += 4)
      if (*read->MemoryReadCode(kDyldLo + at) == 0xd503237f) todo.push_back(kDyldLo + at);
    std::unordered_set<u64> seen(todo.begin(), todo.end());
    while (!todo.empty()) {
      const u64 d = todo.back();
      todo.pop_back();
      next.clear();
      jit.PretranslateCollect(d, next);
      for (u64 n : next)
        if (const u64 pc = n & block_list::kPc; pc >= kDyldLo && pc < g_dyld_hi && seen.insert(n).second) todo.push_back(n);
    }
  }
  char tmp[4300];
  snprintf(tmp, sizeof tmp, "%s.union.%d", image, getpid());
  const size_t bytes = Dynarmic::A64::Jit::SavePersistentCache(*sc, tmp, g_cache_uuid, g_cache_key, image_lo(), g_cache_hi);
  if (bytes && publish(tmp, image)) return bytes;
  unlink(tmp);
  return 0;
}

std::atomic<int> g_union_busy{0};

void union_build() {
  setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 10);
  timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  char image[4200], dir[4300];
  cache_path(image, sizeof image, ".bin");
  cache_path(dir, sizeof dir, ".live");
  std::vector<u64> order = Dynarmic::A64::Jit::ReadPersistentDescriptors(image, g_cache_uuid, g_cache_key);
  const size_t old = order.size();
  std::vector<std::string> read;
  if (DIR* d = opendir(dir)) {
    while (dirent* e = readdir(d)) {
      if (e->d_name[0] == '.' || strstr(e->d_name, ".tmp")) continue;
      std::string p = std::string(dir) + "/" + e->d_name;
      FILE* f = fopen(p.c_str(), "rb");
      if (!f) continue;
      u64 v;
      while (fread(&v, sizeof v, 1, f) == 1) order.push_back(v);
      fclose(f);
      read.push_back(p);
    }
    closedir(d);
  }
  // In the guest's order: the processes' files list blocks as a hash table holds them, and code laid out so had a
  // launch wait for code from memory 70 % of its cycles.
  constexpr u64 kPc = (u64{1} << 56) - 1;
  std::sort(order.begin(), order.end(), [](u64 a, u64 b) { return (a & kPc) != (b & kPc) ? (a & kPc) < (b & kPc) : a < b; });
  order.erase(std::unique(order.begin(), order.end()), order.end());
  // a fiftieth of the image: made for less, a Mac's (3.9 million blocks) took a core for 23 s every 10 min of new apps
  const char* e = getenv("IDROID_JIT_UNION_MIN");
  const long min_new = e && *e ? atol(e) : std::max<long>(4000, static_cast<long>(old / 50));
  const size_t added = order.size() - old;
  if (static_cast<long>(added) < min_new || old == 0) {
    g_union_busy.store(0);
    return;
  }
  const size_t bytes = build_image(order, image);
  if (bytes)
    for (const std::string& p : read) unlink(p.c_str());
  clock_gettime(CLOCK_MONOTONIC, &t1);
  logf("jit cache: union image %s: %zu blocks (%zu from %zu processes' files), %.1f MB, %.1f s", bytes ? "saved" : "not saved",
       order.size(), added, read.size(), bytes / 1048576.0, (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9);
  malloc_trim(0);  // SpringBoard kept 240 MB of what this took
  g_union_busy.store(0);
}

void union_tick() {
  if (!union_on() || !t_cpu) return;
  char name[17] = {};
  prctl(PR_GET_NAME, name);
  static const char* trainer = getenv("IDROID_JIT_CACHE_TRAINER");
  if (strcmp(name, trainer && *trainer ? trainer : "SpringBoard") != 0) return;
  static u64 at = 0;
  const u64 now = coarse_now_s();
  static const long after = [] {
    const char* e = getenv("IDROID_JIT_UNION_AFTER");
    return e && *e ? atol(e) : 180;
  }();
  if (!at) at = now + after;
  if (now < at) return;
  int idle = 0;
  if (!g_union_busy.compare_exchange_strong(idle, 1)) return;
  at = now + 600;
  std::thread(union_build).detach();
}

// The trainer (SpringBoard) saves its translations 45 s after its start, and again 2 min later.
void cache_tick() {
  if (!g_shared) return;
  if (g_image_loaded) {
    union_tick();
    return;
  }
  if (g_saves.load(std::memory_order_relaxed) >= 2) return;
  char name[17] = {};
  prctl(PR_GET_NAME, name);
  static const char* trainer = getenv("IDROID_JIT_CACHE_TRAINER");
  if (strcmp(name, trainer && *trainer ? trainer : "SpringBoard") != 0) return;
  const u64 now = coarse_now_s();
  u64 at = g_save_at.load(std::memory_order_relaxed);
  if (!at) {
    g_save_at.compare_exchange_strong(at, now + 45);
    return;
  }
  if (now < at) return;
  int idle = 0;
  if (!g_saving.compare_exchange_strong(idle, 1)) return;
  g_save_at.store(now + 120, std::memory_order_relaxed);
  cache_save();
  g_saves.fetch_add(1);
  g_saving.store(0);
}

// IDROID_JIT_STATS=1 (debugging): once a minute at most, a process's translations in the log: the blocks it
// translated itself, those of them in the shared cache's range (what a shared image could have served), and the
// image's blocks it ran.
void jit_stats() {
  static const bool on = getenv("IDROID_JIT_STATS") && atoi(getenv("IDROID_JIT_STATS")) == 1;
  static std::atomic<u64> next{0};
  if (!on || !g_shared) return;
  const u64 now = coarse_now_s();
  u64 at = next.load(std::memory_order_relaxed);
  if (now < at || !next.compare_exchange_strong(at, now + 60)) return;
  const size_t all = Dynarmic::A64::Jit::GetDynamicDescriptors(*g_shared, 0, ~0ull).size();
  const size_t in_cache =
      g_cache_hi ? Dynarmic::A64::Jit::GetDynamicDescriptors(*g_shared, g_cache_lo, g_cache_hi).size() : 0;
  const size_t image =
      g_cache_hi ? Dynarmic::A64::Jit::GetUsedImageDescriptors(*g_shared, g_cache_lo, g_cache_hi).size() : 0;
  char name[17] = {};
  prctl(PR_GET_NAME, name);
  logf("jit stats: %s pid %d: own blocks %zu (in the shared cache %zu), image blocks used %zu", name, getpid(), all,
       in_cache, image);
}
}  // namespace

// The idle helper: a native thread in each exec'd process. Every IDROID_IDLE_TICK seconds (20) it reads the process's
// CPU time. A tick with under 1% of a core used is idle; after IDROID_IDLE_DROP_TICKS of them in a row (6: two
// minutes) it drops the blocks the process translated itself (not the shared image's) and gives their memory back:
// their code and its records, about as much again (IDROID_IDLE_DROP=0: off), then trims the host heap so the
// records' memory leaves glibc's arenas too (IDROID_IDLE_TRIM=0: not). Once per idle spell; a busy tick starts
// over. The trainer keeps its translations until its image is saved. Guest threads are held out of translated code
// for the drop (g_hold); one inside it means not idle after all, and the drop waits for the next tick.
namespace {
// `self`: the calling thread's own, which has left translated code for good (drop_old_program)
bool drop_live(const Cpu* self = nullptr) {
  if (!g_shared) return false;
  g_hold.store(1, std::memory_order_seq_cst);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  bool busy = false;
  {
    SpinHold h(g_cpus_lock);
    for (Cpu* c : g_cpus)
      if (c && c != self && c->in_run) busy = true;
  }
  size_t bytes = 0;
  if (!busy) bytes = Dynarmic::A64::Jit::DropLiveTranslations(*g_shared);
  g_hold.store(0, std::memory_order_release);
  static const bool log = getenv("IDROID_IDLE_LOG") && atoi(getenv("IDROID_IDLE_LOG")) == 1;
  if (log) {
    char name[17] = {};
    prctl(PR_GET_NAME, name);
    if (busy)
      logf("jit: %s pid %d idle: a thread is in translated code, drop put off", name, getpid());
    else
      logf("jit: %s pid %d idle: dropped its own translations (%zu KB of code)", name, getpid(), bytes >> 10);
  }
  return !busy;
}
}  // namespace

// See file_trim.h: what the process read of the shared cache, of shared files and of the image. IDROID_IDLE_FILES=0: not.
static void trim_files() {
  static const bool on = !(getenv("IDROID_IDLE_FILES") && atoi(getenv("IDROID_IDLE_FILES")) == 0);
  int pagemap = on && g_shared ? open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC) : -1;
  if (pagemap < 0) return;
  const auto drop = [](void* fd, uint64_t lo, uint64_t hi) { return file_trim::drop_unwritten(*static_cast<int*>(fd), lo, hi); };
  vm::with_ro_cache(drop, &pagemap);
  for (const file_trim::Mapping& m : file_trim::mappings()) {
    if (m.shared) {
      madvise(reinterpret_cast<void*>(m.a), m.b - m.a, MADV_DONTNEED);
      continue;
    }
    // (in steps, so that a thread that translates waits for one at most; every write to the image holds the lock)
    constexpr u64 kStep = 64 << 20;
    bool go = true;
    for (u64 a = m.a, b; go && a < m.b; a = b) {
      b = std::min(m.b, (a | (kStep - 1)) + 1);
      Dynarmic::A64::Jit::LockShared(*g_shared);
      go = drop(&pagemap, a, b);
      Dynarmic::A64::Jit::UnlockShared(*g_shared);
    }
  }
  close(pagemap);
}

// Its last tick (coarse seconds); 0 before it starts. A process forked from one with a helper has none (fork keeps
// only the forking thread), and starts one as it first runs.
namespace {
std::atomic<u64> g_idle_beat{0};

void idle_helper_check() {
  static const bool on = !(getenv("IDROID_IDLE_DROP") && atoi(getenv("IDROID_IDLE_DROP")) == 0);
  static const long tick_s = [] {
    const char* e = getenv("IDROID_IDLE_TICK");
    return e && *e ? atol(e) : 20;
  }();
  if (!on) return;
  const u64 now = coarse_now_s();
  u64 beat = g_idle_beat.load(std::memory_order_relaxed);
  if (beat && now < beat + 3 * static_cast<u64>(tick_s)) return;
  if (!g_idle_beat.compare_exchange_strong(beat, now)) return;  // one starter
  // create_host_thread: a stack of at least 4 MiB of address space (ikernel's static TLS alone is ~284 KiB)
  pthread_t t;
  const int err = create_host_thread(
          &t, nullptr,
          [](void*) -> void* {
            sigset_t all;
            sigfillset(&all);
            pthread_sigmask(SIG_BLOCK, &all, nullptr);  // guest signals go to the guest's threads
            if (getenv("IDROID_IDLE_LOG") && atoi(getenv("IDROID_IDLE_LOG")) == 1) {
              char name[17] = {};
              prctl(PR_GET_NAME, name);
              logf("jit: %s pid %d idle helper started", name, getpid());
            }
            auto num = [](const char* n, long d) {
              const char* e = getenv(n);
              return e && *e ? atol(e) : d;
            };
            static const long tick = num("IDROID_IDLE_TICK", 20);
            static const long need = num("IDROID_IDLE_DROP_TICKS", 6);
            static const char* trainer = getenv("IDROID_JIT_CACHE_TRAINER");
            auto cpu = [] {
              timespec ts;
              clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
              return static_cast<u64>(ts.tv_sec) * 1000000000ull + static_cast<u64>(ts.tv_nsec);
            };
            u64 last = cpu();
            long idle = 0;
            bool dropped = false, napped = false;
            for (;;) {
              g_idle_beat.store(coarse_now_s(), std::memory_order_relaxed);
              timespec d{tick, 0};
              while (nanosleep(&d, &d) != 0 && errno == EINTR) {
              }
              const u64 now = cpu();
              const bool quiet = now - last < static_cast<u64>(tick) * 10000000ull;  // under 1% of a core
              last = now;
              if (!quiet) {
                idle = 0;
                dropped = napped = false;
                continue;
              }
              // First, after one quiet tick, what fills again by itself when the process wakes: the table of block
              // lookups (1 MB), the caches of paths (1.1 MB) and what is free in the heap. Many daemons wake too often
              // for the drop below. IDROID_IDLE_NAP=0: not.
              static const bool nap = num("IDROID_IDLE_NAP", 1) != 0;
              if (nap && !napped) {
                napped = true;
                if (g_shared) Dynarmic::A64::Jit::DropFastDispatch(*g_shared);
                Dynarmic::A64::Jit::DropScratch();
                path::drop_sys_cache();
                trap::drop_local_ino_cache();
                malloc_trim(0);
                trim_files();
              }
              if (++idle < need || dropped) continue;
              if (g_cache_on && !g_image_loaded) {
                char name[17] = {};
                prctl(PR_GET_NAME, name);
                if (strcmp(name, trainer && *trainer ? trainer : "SpringBoard") == 0) continue;
              }
              dropped = drop_live();
              static const bool trim = num("IDROID_IDLE_TRIM", 1) != 0;
              if (dropped && trim) malloc_trim(0);  // the dropped records' memory, back from glibc's arenas
            }
            return nullptr;
          },
          nullptr);
  if (err == 0) {
    pthread_detach(t);
    return;
  }
  g_idle_beat.store(0);
  static std::atomic<int> said{0};  // the pid that said it: a fork's child says it again
  if (said.exchange(getpid()) != getpid())
    logf("jit: pid %d: the idle helper did not start: %s", getpid(), strerror(err));
}
}  // namespace

static std::string g_block_list;  // (ikernel --jit-blocks)
void set_block_list(const char* path) { g_block_list = path ? path : ""; }

// ikernel --jit-list IMAGE OUT: the blocks of an image (<cache dir>/*.bin) as a list to ship
int write_block_list(const char* image, const char* out) {
  uint8_t head[24] = {};
  FILE* f = fopen(image, "rbe");
  const bool got = f && fread(head, sizeof head, 1, f) == 1;
  if (f) fclose(f);
  const std::vector<u64> blocks = got ? Dynarmic::A64::Jit::ReadPersistentDescriptors(image, head + 8, 0) : std::vector<u64>{};
  const std::string list = block_list::encode(blocks, head + 8);
  f = blocks.empty() ? nullptr : fopen(out, "wbe");
  const bool ok = f && fwrite(list.data(), 1, list.size(), f) == list.size();
  if (f && (fclose(f) != 0 || !ok)) f = nullptr;
  fprintf(stderr, "%s: %zu blocks, %zu bytes\n", f ? out : "no list written", blocks.size(), list.size());
  return f ? 0 : 1;
}

void set_cache_dir(const char* dir) {
  if (!dir || !*dir) return;
  snprintf(g_cache_dir, sizeof g_cache_dir, "%s", dir);
  mkdir(g_cache_dir, 0755);
  // this ikernel (its GNU build ID: another build is another key, translated code calls into it; a copy of the same
  // build is the same) and the processor's features
  u64 k = 0xcbf29ce484222325ull;
  dl_iterate_phdr(
      [](dl_phdr_info* info, size_t, void* arg) -> int {
        u64& h = *static_cast<u64*>(arg);
        for (int i = 0; i < info->dlpi_phnum; ++i) {
          const ElfW(Phdr)& ph = info->dlpi_phdr[i];
          if (ph.p_type != PT_NOTE) continue;
          const auto* p = reinterpret_cast<const uint8_t*>(info->dlpi_addr + ph.p_vaddr);
          const auto* end = p + ph.p_memsz;
          while (p + sizeof(ElfW(Nhdr)) <= end) {
            const auto* n = reinterpret_cast<const ElfW(Nhdr)*>(p);
            const uint8_t* desc = p + sizeof *n + ((n->n_namesz + 3) & ~3u);
            if (n->n_type == NT_GNU_BUILD_ID && n->n_namesz == 4 && !memcmp(p + sizeof *n, "GNU", 4))
              for (uint32_t j = 0; j < n->n_descsz; ++j) h = (h ^ desc[j]) * 0x100000001b3ull;
            p = desc + ((n->n_descsz + 3) & ~3u);
          }
        }
        return 1;  // the executable alone (static: the one object)
      },
      &k);
  k ^= Dynarmic::A64::Jit::HostFeatures() * 0x94d049bb133111ebull;
  // the levers that shape translated code
  {
    const Levers& l = levers();
    u64 h = (l.unchecked ? 1 : 0) | (l.stublink ? 2 : 0) | (l.nan_traps ? 4 : 0) | (static_cast<u64>(l.interp) << 8);
    l.pins.ForEach([&](int guest, int) { h = h * 131 + guest; });
    k ^= h * 0xd6e8feb86659fd93ull;
  }
  g_cache_key = k;
  g_cache_on = true;
}

namespace {
// Another build of ikernel (every update of x86sim) or another host CPU is another key: without this the first boot
// after an update translated everything again (77 s against 39 s for an iPhone). What the image used last under another
// key holds is known, so its blocks are translated here, before any guest code runs. In a child: the image is only good
// for processes with the memory layout this one has when it loads it, so nothing may be left in its heap.
bool migrate_image(const char* image) {
  char prefix[4200];
  cache_path(prefix, sizeof prefix, "");
  const std::string own = strrchr(prefix, '/') + 1;
  std::string from;
  time_t last = 0;
  if (DIR* d = opendir(g_cache_dir)) {
    while (dirent* e = readdir(d)) {
      const std::string n = e->d_name;
      struct stat st;
      if (n.size() != own.size() + 4 || n.compare(0, 33, own, 0, 33) != 0 || n.compare(own.size(), 4, ".bin") != 0) continue;
      const std::string p = std::string(g_cache_dir) + "/" + n;
      if (stat(p.c_str(), &st) == 0 && st.st_atime > last) last = st.st_atime, from = p;
    }
    closedir(d);
  }
  const bool shipped = from.empty();  // a new device: from the list that came with ikernel, if one did
  if (shipped) from = g_block_list;
  if (from.empty()) return false;
  timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  const pid_t pid = fork();
  if (pid == 0) {
    signal(SIGALRM, SIG_DFL);
    alarm(120);
    const std::vector<u64> order = shipped ? block_list::decode(block_list::read_file(from.c_str()), g_cache_uuid)
                                           : Dynarmic::A64::Jit::ReadPersistentDescriptors(from, g_cache_uuid, 0);
    _exit(!order.empty() && build_image(order, image) ? 0 : 1);
  }
  int status = 1;
  while (pid > 0 && waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  clock_gettime(CLOCK_MONOTONIC, &t1);
  logf("jit cache: %s from %s %s in %.1f s", status == 0 ? "made" : "not made", shipped ? "the list" : "another build's", from.c_str(),
       (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9);
  return status == 0;
}

// Files nothing used lately go; each build of ikernel left ~170 MB. Another key's: when its image was not loaded for a
// day. This one's: mapped copies made for another layout (dynarmic's .map files; a missing one is made again). A
// process that has one mapped keeps it.
void drop_old_images() {
  namespace fs = std::filesystem;
  char prefix[4200];
  cache_path(prefix, sizeof prefix, "");
  const std::string own = strrchr(prefix, '/') + 1;
  const auto unused_days = [](const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 ? (time(nullptr) - st.st_atime) / 86400 : 1 << 20;
  };
  std::error_code ec;
  std::vector<fs::path> old;
  for (const auto& e : fs::directory_iterator(g_cache_dir, ec)) {
    const std::string n = e.path().filename();
    if (n.size() <= own.size() || n.compare(0, 33, own, 0, 33) != 0) continue;
    if (n.compare(0, own.size(), own) == 0
            // (the file system itself notes a use only once a day)
            ? n.find(".map") != std::string::npos && unused_days(e.path()) >= 2
            : unused_days(std::string(g_cache_dir) + "/" + n.substr(0, own.size()) + ".bin") >= 1)
      old.push_back(e.path());
  }
  for (const auto& p : old) fs::remove_all(p, ec);
  if (!old.empty()) logf("jit cache: %zu unused files removed", old.size());
}
}  // namespace

void cache_mapped(uint64_t base, uint64_t size, uint64_t dyld, uint64_t dyld_entry) {
  // the first process only (a fork keeps what it loaded), before any guest code ran
  static bool once = false;
  if (!g_cache_on || once || !g_shared || !size) return;
  once = true;
  memcpy(g_cache_uuid, reinterpret_cast<const void*>(base + 0x58), 16);  // dyld_cache_header.uuid
  g_cache_lo = base;
  g_cache_hi = base + size;
  u64 text = 0;
  if (const void* kept = loader::kept_dyld_text(&text)) munmap(const_cast<void*>(kept), text);
  if (text && dyld == kDyldLo && kDyldLo + text <= base) {
    g_dyld_hi = kDyldLo + text;
    g_dyld_entry = dyld_entry;
  }
  // The Objective-C runtime keeps flags in the top byte of the pointers in class data, and uses them so. Its blocks drop it from
  // the start: left to find out by faults (fastmem_unchecked), every process had 550 of them fault eight times each, made its
  // own and linked those into the image: 22 MB of its pages in a phone, soon after the start.
  if (u64 objc, n; loader::cache_image_text("/usr/lib/libobjc.A.dylib", &objc, &n)) Dynarmic::A64::Jit::SetTaggedCode(objc, objc + n);
  else logf("jit cache: no Objective-C runtime in the shared cache");
  if (getenv("IDROID_JIT_CACHE_LOAD") && atoi(getenv("IDROID_JIT_CACHE_LOAD")) == 0) return;
  char path[4200];
  cache_path(path, sizeof path, ".bin");
  struct stat st{};
  if (stat(path, &st) != 0 && !(migrate_image(path) && stat(path, &st) == 0)) {
    logf("jit cache: none yet at %s", path);
    return;
  }
  timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  // shared_image: the relocated code is a file every process maps (MAP_PRIVATE: pages stay shared until one is
  // written), its blocks a static index (no per-process metadata). The layout must be the same in every boot
  // (ikernel is static and runs without ASLR: x86sim's boot sets ADDR_NO_RANDOMIZE).
  // the mappings noted so far (the cache itself, the first program) precede every translation: none is to drop.
  // Applied later they would invalidate the loaded image's blocks (writing to its pages in every process).
  g_applied.store(g_gen.load(std::memory_order_acquire), std::memory_order_release);
  const size_t n = Dynarmic::A64::Jit::LoadPersistentCache(*g_shared, path, g_cache_uuid, g_cache_key, image_lo(), g_cache_hi, true);
  g_image_loaded = n != 0;
  if (n) {
    // in use (drop_old_images); the time it was written is part of its .map's name
    const timespec used[2] = {{0, UTIME_NOW}, {0, UTIME_OMIT}};
    utimensat(AT_FDCWD, path, used, 0);
    drop_old_images();
  }
  if (!n) g_dyld_hi = 0;
  const size_t fallbacks = n ? Dynarmic::A64::Jit::MakeImageFallbacks(*g_shared) : 0;  // every process is forked from this one
  clock_gettime(CLOCK_MONOTONIC, &t1);
  logf("jit cache: loaded %zu blocks from %s (%.1f MB, %zu fallbacks, %.0f ms)", n, path, st.st_size / 1048576.0, fallbacks,
       (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
}

namespace {
bool g_quiet_cache = false;
}

void quiet_cache_notes(bool on) { g_quiet_cache = on; }

DyldTextMapping::DyldTextMapping(uint64_t at, uint64_t size) {
  g_dyld_mapping = g_image_loaded && at == kDyldLo && at + size == g_dyld_hi;
}
DyldTextMapping::~DyldTextMapping() { g_dyld_mapping = false; }

// Guest mappings changed: their old translations go (by each thread before it next runs). `code`: what is there now may run.
void note_mapping(uint64_t addr, uint64_t len, bool code) {
  if (!len || addr >= vm::guest_hi() || addr + len <= vm::reserved_lo()) return;
  if (g_image_loaded && (!code || g_dyld_mapping) && addr < g_dyld_hi && addr + len > kDyldLo) {
    if (addr < kDyldLo) note_mapping(addr, kDyldLo - addr, code);
    if (addr + len > g_dyld_hi) note_mapping(g_dyld_hi, addr + len - g_dyld_hi, code);
    return;
  }
  // Quiet (a remap of the same cache as another variant): the cache's range is left out, the rest goes as before.
  // vm::reset's PROT_NONE over the whole guest range is one such mapping: taken whole, it dropped every block of the
  // shared image and unpatched every site into them, writing to all of the image's pages.
  if (g_quiet_cache && g_cache_hi && addr < g_cache_hi && addr + len > g_cache_lo) {
    if (addr < g_cache_lo) note_mapping(addr, g_cache_lo - addr, code);
    if (addr + len > g_cache_hi) note_mapping(g_cache_hi, addr + len - g_cache_hi, code);
    return;
  }
  SpinHold h(g_ring_lock);
  const u64 g = g_gen.load(std::memory_order_relaxed);
  g_ring[g % kRing] = {addr, len};
  g_gen.store(g + 1, std::memory_order_release);
}

void drop_old_program() {
  // Without an image a fork's translations of the shared cache are all a new program has of it.
  if (!g_image_loaded || drop_live(t_cpu)) return;
  // Some other thread runs still: what the old program had where dyld is now (note_mapping left it) goes one by one.
  if (g_dyld_hi) note_mapping(kDyldLo, g_dyld_hi - kDyldLo, true);
}

void cache_code_changed(uint64_t addr, uint64_t len) {
  const bool q = g_quiet_cache;
  g_quiet_cache = false;
  note_mapping(addr, len, true);
  g_quiet_cache = q;
}

}  // namespace idroid::jit

using idroid::guest_ucontext_t;
using idroid::ThreadHost;
using idroid::jit::Cpu;
using idroid::jit::t_cpu;

// regs: x0..x7, sp, pc, x18
extern "C" void idroid_enter_guest_regs(const uint64_t* regs) {
  ThreadHost* th = idroid_thread_host_for_enter();
  auto& m = th->fast_uc.uc_mcontext;
  memset(m.regs, 0, sizeof m.regs);
  for (int i = 0; i < 8; ++i) m.regs[i] = regs[i];
  m.sp = regs[8];
  m.pc = regs[9];
  m.regs[18] = regs[10];
  m.pstate = 0;
  memset(th->fast_q, 0, sizeof th->fast_q);
  th->fast_fpsr = 0;
  th->fast_fpcr = 0;
  idroid::jit::enter(th);
}

// state: arm_thread_state64 (x0..x28, fp, lr, sp, pc, cpsr)
extern "C" void idroid_enter_guest_state(const uint64_t* s) {
  ThreadHost* th = idroid_thread_host_for_enter();
  auto& m = th->fast_uc.uc_mcontext;
  for (int i = 0; i < 29; ++i) m.regs[i] = s[i];
  m.regs[29] = s[29];
  m.regs[30] = s[30];
  m.sp = s[31];
  m.pc = s[32];
  m.regs[16] = m.pc;  // natively x16 carries the branch to pc
  uint32_t cpsr;
  memcpy(&cpsr, reinterpret_cast<const uint8_t*>(s) + 264, 4);
  m.pstate = cpsr & 0xf0000000u;
  memset(th->fast_q, 0, sizeof th->fast_q);
  th->fast_fpsr = 0;
  th->fast_fpcr = 0;
  idroid::jit::enter(th);
}

// Every signal the kernel takes (installed where natively entry.S's idroid_signal_entry is).
extern "C" void idroid_signal_entry(int sig, siginfo_t* si, void* ctx) {
  auto* hc = static_cast<ucontext_t*>(ctx);
  const uint64_t rip = static_cast<uint64_t>(hc->uc_mcontext.gregs[REG_RIP]);
  const int saved_errno = errno;
  if (Dynarmic::A64::HandleNaNTrap(sig, si, ctx)) return;
  Cpu* c = t_cpu;
  if ((sig == SIGSEGV || sig == SIGBUS) && si->si_code > 0) {
    const uint64_t a = reinterpret_cast<uint64_t>(si->si_addr);
    if (idroid_jit_resolve_fault(sig, si->si_code, rip, a)) {
      errno = saved_errno;
      return;
    }
    if (rip >= reinterpret_cast<uint64_t>(idroid_guest_word_fault_lo) &&
        rip < reinterpret_cast<uint64_t>(idroid_guest_word_fault_hi)) {
      hc->uc_mcontext.gregs[REG_RIP] = reinterpret_cast<greg_t>(idroid_guest_word_recover);
      errno = saved_errno;
      return;
    }
    if (c && c->in_access) idroid::jit::guest_fault(c, sig, si);
    // Translated code's own accesses: dynarmic sends them to the memory callbacks, which
    // fault again in host code (above) if the guest's address is bad.
    if (!idroid::jit::t_chained && Dynarmic::Backend::IsJitCodeAddress(rip)) {
      struct sigaction& d = sig == SIGSEGV ? idroid::jit::g_dynarmic_segv : idroid::jit::g_dynarmic_bus;
      if (d.sa_flags & SA_SIGINFO && d.sa_sigaction) {
        if (c) idroid::jit::t_fault_block = c->jit->GuestBlockAtHostAddress(rip).value_or(0);
        idroid::jit::t_chained = 1;
        d.sa_sigaction(sig, si, ctx);
        idroid::jit::t_chained = 0;
        errno = saved_errno;
        return;
      }
    }
    idroid::jit::host_fault(sig, si, hc);
  }
  if ((sig == SIGILL || sig == SIGTRAP || sig == SIGFPE || sig == SIGSYS) && si->si_code > 0)
    idroid::jit::host_fault(sig, si, hc);
  if (sig == idroid::kCancelSignal) {
    if (idroid::ThreadHost* th = idroid::current_thread()) {
      if (rip >= reinterpret_cast<uint64_t>(idroid_cancel_syscall_lo) &&
          rip < reinterpret_cast<uint64_t>(idroid_cancel_syscall_hi) &&
          idroid::pthread_cancel::should_cancel_active(&th->cancel_flags)) {
        hc->uc_mcontext.gregs[REG_RIP] = reinterpret_cast<greg_t>(idroid_cancel_syscall_eintr);
      }
    }
  }
  if (sig == idroid::kDebugAttachSignal && si && si->si_code == SI_QUEUE &&
      si->si_value.sival_int == idroid::gdbstub::kToolSigValue) {
    idroid::gdbstub::note_request_signal();
    if (c && c->in_run) c->jit->HaltExecution(idroid::jit::kHaltAsync);
    errno = saved_errno;
    return;
  }
  if (sig == idroid::kDumpSignal && !(c && c->in_run)) {
    // Where the kernel itself is (symbolize with addr2line -e ikernel).
    const auto& g = hc->uc_mcontext.gregs;
    char line[512];
    int n = snprintf(line, sizeof line, "ikernel: host tid %d rip %#llx", static_cast<int>(gettid()),
                     (unsigned long long)g[REG_RIP]);
    uint64_t fp = g[REG_RBP];
    for (int i = 0; i < 24 && fp && !(fp & 7) && n < static_cast<int>(sizeof line) - 24; ++i) {
      uint64_t f[2];
      iovec l{f, 16}, r{reinterpret_cast<void*>(fp), 16};
      if (process_vm_readv(getpid(), &l, 1, &r, 1, 0) != 16 || !f[1]) break;
      n += snprintf(line + n, sizeof line - n, " %#llx", (unsigned long long)f[1]);
      if (f[0] <= fp) break;
      fp = f[0];
    }
    idroid::logf("%s", line);
  }
  // Asynchronous: recorded as for a thread outside guest code (its fast_uc frame is not
  // current while it runs translated code); the safepoint after the run delivers it.
  guest_ucontext_t outside;
  memset(&outside.uc_mcontext, 0, offsetof(idroid::guest_mcontext_t, __reserved));
  idroid_signal_dispatch(sig, si, &outside, 0);
  if (c && c->in_run) c->jit->HaltExecution(idroid::jit::kHaltAsync);
  errno = saved_errno;
}

bool idroid::prof::read_registers(void* cpu, Registers* out) {
  auto* c = static_cast<idroid::jit::Cpu*>(cpu);
  if (!c->th) return false;
  out->in_guest = c->in_run;
  const auto& m = c->th->fast_uc.uc_mcontext;
  out->pc = c->in_run ? c->jit->GetPC() : m.pc;
  out->lr = c->in_run ? c->jit->GetRegister(30) : m.regs[30];
  out->fp = c->in_run ? c->jit->GetRegister(29) : m.regs[29];
  return true;
}

uint64_t idroid::prof::block_at(void* cpu, uint64_t host_ip) {
  return static_cast<idroid::jit::Cpu*>(cpu)->jit->GuestBlockAtHostAddress(host_ip).value_or(0);
}

extern "C" void idroid_jit_init() {
  using namespace idroid::jit;
  // dynarmic installs its fault handler with its first Jit: make one now, then put the
  // kernel's handler in front of it (translated code's faults are chained to dynarmic's).
  { Cpu probe; }
  struct sigaction sa{};
  sa.sa_sigaction = idroid_signal_entry;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  if (sigaction(SIGSEGV, &sa, &g_dynarmic_segv) != 0 || sigaction(SIGBUS, &sa, &g_dynarmic_bus) != 0)
    idroid::fatal("jit: sigaction");
  if (g_dynarmic_segv.sa_sigaction == idroid_signal_entry) g_dynarmic_segv = {};
  if (g_dynarmic_bus.sa_sigaction == idroid_signal_entry) g_dynarmic_bus = {};
  // No thread is translating as the process forks (the child would find the translator's lock
  // taken for good). In the child only the forking thread is left: the others' Cpus are not.
  pthread_atfork(
      [] {
        if (g_shared) Dynarmic::A64::Jit::LockShared(*g_shared);
      },
      [] {
        if (g_shared) Dynarmic::A64::Jit::UnlockShared(*g_shared);
      },
      [] {
        if (g_shared) Dynarmic::A64::Jit::ResetSharedLockInChild(*g_shared);
        idroid::gdbstub::reset_after_fork();
        if (t_cpu) {
          t_cpu->dbg.tid = static_cast<int>(gettid());
          idroid::gdbstub::register_thread(&t_cpu->dbg);
        }
        g_idle_beat.store(0);  // no helper here: with the parent's last beat none started in a process's first minute
        g_ring_lock.store(0);
        g_apply_lock.store(0);
        g_cpus_lock.store(0);
        for (Cpu*& p : g_cpus)
          if (p && p != t_cpu) p = nullptr;
      });
}

// Host mappings of guest memory, wrapped (-Wl,--wrap): a change drops the translations of
// the range.
extern "C" {
void* __real_mmap(void* a, size_t len, int prot, int flags, int fd, off_t off);
int __real_munmap(void* a, size_t len);
int __real_mprotect(void* a, size_t len, int prot);
void* __real_mremap(void* old, size_t old_len, size_t new_len, int flags, ...);

void* __wrap_mmap(void* a, size_t len, int prot, int flags, int fd, off_t off) {
  void* r = __real_mmap(a, len, prot, flags, fd, off);
  if (r != MAP_FAILED) idroid::jit::note_mapping(reinterpret_cast<uint64_t>(r), len, prot & PROT_EXEC);
  return r;
}
int __wrap_munmap(void* a, size_t len) {
  int r = __real_munmap(a, len);
  if (r == 0) idroid::jit::note_mapping(reinterpret_cast<uint64_t>(a), len, false);
  return r;
}
int __wrap_mprotect(void* a, size_t len, int prot) {
  int r = __real_mprotect(a, len, prot);
  if (r == 0 && (prot & PROT_EXEC)) idroid::jit::note_mapping(reinterpret_cast<uint64_t>(a), len, true);
  return r;
}
void* __wrap_mremap(void* old, size_t old_len, size_t new_len, int flags, ...) {
  void* want = nullptr;
  if (flags & MREMAP_FIXED) {
    va_list ap;
    va_start(ap, flags);
    want = va_arg(ap, void*);
    va_end(ap);
  }
  void* r = __real_mremap(old, old_len, new_len, flags, want);
  if (r != MAP_FAILED) {
    idroid::jit::note_mapping(reinterpret_cast<uint64_t>(old), old_len, false);
    idroid::jit::note_mapping(reinterpret_cast<uint64_t>(r), new_len, true);
  }
  return r;
}
}

#endif  // IDROID_JIT
