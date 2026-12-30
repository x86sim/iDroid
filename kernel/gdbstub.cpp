// SPDX-License-Identifier: GPL-3.0-or-later
//
// GDB remote serial protocol stub for LLDB (`x86sim debug`) inside ikernel's JIT backend.
// Speaks the Darwin flavour LLDB expects from debugserver over a Unix socket at
// <debug_dir>/x86sim-dbg-<UDID>-<guest_pid>.sock.
//
// Zero overhead while no debugger is attached: one relaxed atomic load per run_loop iteration
// and one per MemoryReadCode while breakpoints exist.

#include "gdbstub.h"
#include "identity.h"
#include "jit.h"
#include "log.h"
#include "proc.h"
#include "prof.h"
#include "signals.h"

#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace idroid::gdbstub {

std::atomic<int> g_on{0};
std::atomic<int> g_nbp{0};
std::atomic<int> g_req{0};

namespace {

constexpr int kMaxBp = 512;
constexpr uint64_t kTbi = 0x00ffffffffffffffull;
constexpr int kNRegs = 68;
constexpr int kRegBytes = 788;

std::atomic<uint64_t> g_bp[kMaxBp];
std::atomic<int> g_bp_hi{0};
thread_local uint64_t t_skip = 0;

std::atomic<int> g_stop{0};
std::atomic<uint32_t> g_gen{0};
std::atomic<bool> g_started{false};
std::atomic<int> g_session_fd{-1};
int g_evfd = -1;
char g_sock_path[128] = {};
std::atomic<bool> g_sock_ready{false};

std::mutex g_thr_mu;
std::vector<ThreadState*> g_threads;

enum Reason { kNone = 0, kBreakpoint, kTrace, kException, kSignal };
enum Action { kCont = 0, kStep = 1, kHold = 2 };

int futex_call(std::atomic<uint32_t>* w, int op, uint32_t v, const timespec* ts) {
  return static_cast<int>(syscall(SYS_futex, reinterpret_cast<uint32_t*>(w), op, v, ts, nullptr, 0));
}

void notify() {
  const uint64_t one = 1;
  if (g_evfd >= 0 && write(g_evfd, &one, 8) < 0) {}
}

void wake_all() {
  g_gen.fetch_add(1, std::memory_order_release);
  futex_call(&g_gen, FUTEX_WAKE_PRIVATE, 0x7fffffff, nullptr);
}

void report(ThreadState& t, int reason, int sig, uint64_t metype = 0, uint64_t code = 0, uint64_t sub = 0) {
  t.reason = reason;
  t.sig = sig;
  t.reported = false;
  t.metype = metype;
  t.code = code;
  t.sub = sub;
  g_stop.store(1, std::memory_order_release);
  notify();
}

void park(ThreadState& t) {
  t.parked.store(1, std::memory_order_release);
  while (g_on.load(std::memory_order_acquire) &&
         (g_stop.load(std::memory_order_acquire) || t.action.load(std::memory_order_acquire) == kHold)) {
    const uint32_t gen = g_gen.load(std::memory_order_acquire);
    if (!g_on.load(std::memory_order_acquire) ||
        (!g_stop.load(std::memory_order_acquire) && t.action.load(std::memory_order_acquire) != kHold))
      break;
    timespec ts{0, 50 * 1000000};
    futex_call(&g_gen, FUTEX_WAIT_PRIVATE, gen, &ts);
  }
  t.parked.store(0, std::memory_order_release);
}

// ---- GDB RSP framing ----------------------------------------------------------------------------------------------

struct Io {
  int fd;
  bool noack = false;
  std::string in;
};

bool write_all(int fd, const void* p, size_t n) {
  const auto* b = static_cast<const uint8_t*>(p);
  while (n) {
    ssize_t k = write(fd, b, n);
    if (k < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (k == 0) return false;
    b += k;
    n -= static_cast<size_t>(k);
  }
  return true;
}

bool io_send(Io& io, const std::string& payload) {
  uint8_t cksum = 0;
  for (unsigned char c : payload) cksum += c;
  char tail[4];
  snprintf(tail, sizeof tail, "#%02x", cksum);
  std::string pkt;
  pkt.reserve(payload.size() + 4);
  pkt += '$';
  pkt += payload;
  pkt += tail;
  return write_all(io.fd, pkt.data(), pkt.size());
}

int io_get(Io& io, std::string& out, int timeout_ms) {
  out.clear();
  for (;;) {
    while (!io.in.empty()) {
      const char c = io.in[0];
      if (c == '+' || c == '-') {
        io.in.erase(0, 1);
        continue;
      }
      if (c == 0x03) {
        io.in.erase(0, 1);
        return 2;  // interrupt
      }
      if (c != '$') {
        io.in.erase(0, 1);
        continue;
      }
      size_t hash = io.in.find('#', 1);
      if (hash == std::string::npos || hash + 2 >= io.in.size()) break;
      out = io.in.substr(1, hash - 1);
      io.in.erase(0, hash + 3);
      if (!io.noack) write_all(io.fd, "+", 1);
      return 1;
    }
    pollfd pf{io.fd, POLLIN, 0};
    int r = poll(&pf, 1, timeout_ms);
    if (r == 0) return 0;
    if (r < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    char buf[4096];
    ssize_t n = read(io.fd, buf, sizeof buf);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      return -1;
    }
    io.in.append(buf, static_cast<size_t>(n));
  }
}

std::string fmt(const char* f, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, f);
  int n = vsnprintf(buf, sizeof buf, f, ap);
  va_end(ap);
  return std::string(buf, n > 0 ? std::min<size_t>(static_cast<size_t>(n), sizeof buf - 1) : 0);
}

std::string hexs(const void* p, size_t n) {
  static const char H[] = "0123456789abcdef";
  const auto* b = static_cast<const uint8_t*>(p);
  std::string s;
  s.reserve(n * 2);
  for (size_t i = 0; i < n; ++i) {
    s += H[b[i] >> 4];
    s += H[b[i] & 15];
  }
  return s;
}

std::string hexstr(const std::string& s) { return hexs(s.data(), s.size()); }

int hv(char c) {
  return c >= '0' && c <= '9' ? c - '0'
       : c >= 'a' && c <= 'f' ? c - 'a' + 10
       : c >= 'A' && c <= 'F' ? c - 'A' + 10
                              : -1;
}

bool unhex(const std::string& s, std::vector<uint8_t>& out) {
  if (s.size() & 1) return false;
  out.resize(s.size() / 2);
  for (size_t i = 0; i < out.size(); ++i) {
    int a = hv(s[2 * i]), b = hv(s[2 * i + 1]);
    if (a < 0 || b < 0) return false;
    out[i] = static_cast<uint8_t>((a << 4) | b);
  }
  return true;
}

uint64_t num(const std::string& s, size_t* end, size_t off) {
  uint64_t v = 0;
  size_t i = off;
  while (i < s.size()) {
    int d = hv(s[i]);
    if (d < 0) break;
    v = (v << 4) | static_cast<uint64_t>(d);
    ++i;
  }
  if (end) *end = i;
  return v;
}

// ---- ARM64 registers ----------------------------------------------------------------------------------------------

int reg_size(int n) { return n <= 32 ? 8 : n == 33 || n >= 66 ? 4 : 16; }
int reg_off(int n) { return n <= 32 ? 8 * n : n == 33 ? 264 : n < 66 ? 268 + 16 * (n - 34) : 780 + 4 * (n - 66); }

std::string reg_info(int n) {
  if (n < 0 || n >= kNRegs) return "E45";
  const char* set = n < 34 ? "General Purpose Registers" : "Floating Point Registers";
  const char* enc = n >= 34 && n < 66 ? "vector" : "uint";
  const char* fm = n >= 34 && n < 66 ? "vector-uint8" : "hex";
  std::string nm;
  std::string extra;
  if (n <= 28) {
    nm = fmt("x%d", n);
    if (n <= 7) extra = fmt("generic:arg%d;", n + 1);
  } else if (n == 29) {
    nm = "fp";
    extra = "alt-name:x29;generic:fp;";
  } else if (n == 30) {
    nm = "lr";
    extra = "alt-name:x30;generic:ra;";
  } else if (n == 31) {
    nm = "sp";
    extra = "generic:sp;";
  } else if (n == 32) {
    nm = "pc";
    extra = "generic:pc;";
  } else if (n == 33) {
    nm = "cpsr";
    extra = "generic:flags;";
  } else if (n < 66) {
    nm = fmt("v%d", n - 34);
  } else if (n == 66) {
    nm = "fpsr";
  } else {
    nm = "fpcr";
  }
  int dw = n <= 32 ? n : (n >= 34 && n < 66 ? n + 30 : -1);
  std::string r = fmt("name:%s;%sbitsize:%d;offset:%d;encoding:%s;format:%s;set:%s;",
                      nm.c_str(), extra.c_str(), reg_size(n) * 8, reg_off(n), enc, fm, set);
  if (dw >= 0) r += fmt("ehframe:%d;dwarf:%d;", dw, dw);
  return r;
}

void get_regs(ThreadState& t, uint8_t* o) {
  memset(o, 0, kRegBytes);
  if (!t.th) return;
  const auto& m = t.th->fast_uc.uc_mcontext;
  memcpy(o, m.regs, 31 * 8);
  memcpy(o + 31 * 8, &m.sp, 8);
  memcpy(o + 32 * 8, &m.pc, 8);
  uint32_t cpsr = static_cast<uint32_t>(m.pstate) & 0xf0000000u;
  memcpy(o + 264, &cpsr, 4);
  memcpy(o + 268, t.th->fast_q, 32 * 16);
  memcpy(o + 780, &t.th->fast_fpsr, 4);
  memcpy(o + 784, &t.th->fast_fpcr, 4);
}

void set_regs(ThreadState& t, const uint8_t* o, bool vec = true) {
  if (!t.th) return;
  auto& m = t.th->fast_uc.uc_mcontext;
  memcpy(m.regs, o, 31 * 8);
  memcpy(&m.sp, o + 31 * 8, 8);
  memcpy(&m.pc, o + 32 * 8, 8);
  uint32_t cpsr = 0;
  memcpy(&cpsr, o + 264, 4);
  m.pstate = cpsr & 0xf0000000u;
  if (vec) {
    memcpy(t.th->fast_q, o + 268, 32 * 16);
    memcpy(&t.th->fast_fpsr, o + 780, 4);
    memcpy(&t.th->fast_fpcr, o + 784, 4);
  }
}

// ---- thread control -----------------------------------------------------------------------------------------------

std::vector<ThreadState*> threads_sorted() {
  std::vector<ThreadState*> v = g_threads;
  std::sort(v.begin(), v.end(), [](ThreadState* a, ThreadState* b) { return a->tid < b->tid; });
  return v;
}

ThreadState* find_thread(int tid) {
  for (ThreadState* t : g_threads)
    if (t->tid == tid) return t;
  return nullptr;
}

bool thread_stopped(ThreadState* t) {
  if (t->parked.load(std::memory_order_acquire)) return true;
  if (t->in_run && !__atomic_load_n(t->in_run, __ATOMIC_ACQUIRE)) return true;
  return false;
}

void stop_all() {
  g_stop.store(1, std::memory_order_release);
  for (int k = 0; k < 3000; ++k) {
    bool all = true;
    {
      std::lock_guard<std::mutex> l(g_thr_mu);
      for (ThreadState* t : g_threads) {
        if (!thread_stopped(t)) {
          all = false;
          if (t->halt && t->cpu) t->halt(t->cpu);
        }
      }
    }
    if (all) return;
    usleep(1000);
  }
  logf("debug: some threads did not stop in 3 s");
}

std::string thread_name(int tid) {
  char p[64], b[64] = "";
  snprintf(p, sizeof p, "/proc/self/task/%d/comm", tid);
  int fd = open(p, O_RDONLY | O_CLOEXEC);
  if (fd >= 0) {
    ssize_t n = read(fd, b, sizeof b - 1);
    if (n > 0) b[n] = 0;
    close(fd);
  }
  std::string s = b;
  while (!s.empty() && s.back() == '\n') s.pop_back();
  return s;
}

int g_sel = 0;
int g_stop_tid = 0;

std::string stop_packet(ThreadState& t) {
  const int sig = t.reason ? t.sig : 0;
  std::string r = fmt("T%02xthread:%x;", sig, t.tid);
  const std::string nm = thread_name(t.tid);
  if (!nm.empty()) r += "hexname:" + hexstr(nm) + ";";
  auto all = threads_sorted();
  r += "threads:";
  for (size_t i = 0; i < all.size(); ++i) r += fmt("%s%x", i ? "," : "", all[i]->tid);
  r += ";thread-pcs:";
  for (size_t i = 0; i < all.size(); ++i) {
    uint64_t pc = all[i]->th ? all[i]->th->fast_uc.uc_mcontext.pc : 0;
    r += fmt("%s%lx", i ? "," : "", static_cast<unsigned long>(pc));
  }
  r += ";";
  uint8_t regs[kRegBytes];
  get_regs(t, regs);
  for (int n : {29, 30, 31, 32}) r += fmt("%02x:", n) + hexs(regs + reg_off(n), 8) + ";";
  switch (t.reason) {
    case kBreakpoint:
      r += "reason:breakpoint;";
      break;
    case kTrace:
      r += "reason:trace;";
      break;
    case kException:
      r += fmt("metype:%lx;mecount:2;medata:%lx;medata:%lx;reason:exception;",
               static_cast<unsigned long>(t.metype), static_cast<unsigned long>(t.code),
               static_cast<unsigned long>(t.sub));
      break;
    case kSignal:
      r += "reason:signal;";
      break;
    default:
      break;
  }
  return r;
}

std::string report_stop(int interrupt_sig) {
  std::lock_guard<std::mutex> l(g_thr_mu);
  auto all = threads_sorted();
  if (all.empty()) return "W00";
  ThreadState* pick = nullptr;
  for (ThreadState* t : all)
    if (t->reason && !t->reported) {
      pick = t;
      break;
    }
  if (!pick)
    for (ThreadState* t : all)
      if (t->reason) {
        pick = t;
        break;
      }
  if (!pick) {
    for (ThreadState* t : all)
      if (t->tid == static_cast<int>(getpid())) pick = t;
    if (!pick) pick = all[0];
    if (interrupt_sig) {
      pick->reason = kSignal;
      pick->sig = interrupt_sig;
    }
  }
  pick->reported = true;
  g_sel = g_stop_tid = pick->tid;
  return stop_packet(*pick);
}

void resume(const std::map<int, int>& acts, int dflt) {
  {
    std::lock_guard<std::mutex> l(g_thr_mu);
    for (ThreadState* t : g_threads) {
      auto it = acts.find(t->tid);
      const int a = it != acts.end() ? it->second : dflt;
      t->action.store(a, std::memory_order_release);
      if (a != kHold) {
        t->reason = kNone;
        t->reported = false;
      }
    }
  }
  uint64_t v;
  while (read(g_evfd, &v, 8) == 8) {}
  g_stop.store(0, std::memory_order_release);
  wake_all();
}

// ---- memory & breakpoints -----------------------------------------------------------------------------------------

size_t read_mem(uint64_t a, uint8_t* o, size_t n) {
  iovec l{o, n}, r{reinterpret_cast<void*>(a), n};
  ssize_t k = process_vm_readv(getpid(), &l, 1, &r, 1, 0);
  if (k == static_cast<ssize_t>(n)) return n;
  size_t done = 0;
  while (done < n) {
    const size_t c = std::min<size_t>(n - done, 0x1000 - ((a + done) & 0xfff));
    iovec l2{o + done, c}, r2{reinterpret_cast<void*>(a + done), c};
    if (process_vm_readv(getpid(), &l2, 1, &r2, 1, 0) != static_cast<ssize_t>(c)) break;
    done += c;
  }
  return done;
}

bool write_mem(uint64_t a, const uint8_t* p, size_t n) {
  static int memfd = open("/proc/self/mem", O_RDWR | O_CLOEXEC);
  bool ok = memfd >= 0 && pwrite(memfd, p, n, static_cast<off_t>(a)) == static_cast<ssize_t>(n);
  if (!ok) {
    iovec l{const_cast<uint8_t*>(p), n}, r{reinterpret_cast<void*>(a), n};
    ok = process_vm_writev(getpid(), &l, 1, &r, 1, 0) == static_cast<ssize_t>(n);
  }
  if (ok) jit::invalidate(a & ~3ull, ((a & 3) + n + 3) & ~3ull);
  return ok;
}

std::string region_info(uint64_t a) {
  FILE* m = fopen("/proc/self/maps", "r");
  if (!m) return "E01";
  char line[768];
  uint64_t next = ~0ull;
  std::string r;
  while (fgets(line, sizeof line, m)) {
    unsigned long lo, hi;
    char perm[8] = "", path[512] = "";
    if (sscanf(line, "%lx-%lx %7s %*s %*s %*s %511[^\n]", &lo, &hi, perm, path) < 3) continue;
    if (a >= lo && a < hi) {
      std::string p;
      if (perm[0] == 'r') p += 'r';
      if (perm[1] == 'w') p += 'w';
      if (perm[2] == 'x' || (perm[0] == 'r' && path[0] == '/')) p += 'x';
      r = fmt("start:%lx;size:%lx;permissions:%s;", lo, hi - lo, p.c_str());
      break;
    }
    if (lo > a && lo < next) next = lo;
  }
  fclose(m);
  if (r.empty())
    r = fmt("start:%lx;size:%lx;", static_cast<unsigned long>(a),
            static_cast<unsigned long>((next == ~0ull ? 0x800000000000ull : next) - a));
  return r;
}

bool bp_active(uint64_t a) {
  for (int i = 0, n = g_bp_hi.load(std::memory_order_acquire); i < n; ++i)
    if (g_bp[i].load(std::memory_order_relaxed) == a) return true;
  return false;
}

bool bp_set(uint64_t a) {
  a &= kTbi;
  if (bp_active(a)) return true;
  for (int i = 0; i < kMaxBp; ++i) {
    uint64_t z = 0;
    if (g_bp[i].compare_exchange_strong(z, a)) {
      int hi = g_bp_hi.load();
      while (hi < i + 1 && !g_bp_hi.compare_exchange_weak(hi, i + 1)) {}
      g_nbp.fetch_add(1, std::memory_order_release);
      jit::invalidate(a >= 4092 ? a - 4092 : 0, a >= 4092 ? 4096 : a + 4);
      return true;
    }
  }
  return false;
}

void bp_clear(uint64_t a) {
  a &= kTbi;
  for (int i = 0, n = g_bp_hi.load(std::memory_order_acquire); i < n; ++i) {
    uint64_t e = a;
    if (g_bp[i].compare_exchange_strong(e, 0)) {
      g_nbp.fetch_sub(1, std::memory_order_release);
      jit::invalidate(a, 4);
    }
  }
}

void bp_clear_all() {
  for (int i = 0, n = g_bp_hi.load(std::memory_order_acquire); i < n; ++i)
    if (uint64_t a = g_bp[i].load(std::memory_order_relaxed)) bp_clear(a);
}

const char* ostype_name() {
  if (identity::tv()) return "tvos";
  if (identity::watch()) return "watchos";
  if (identity::mac()) return "macosx";
  return "ios";
}

std::string process_info() {
  return fmt("pid:%x;parent-pid:%x;real-uid:%x;real-gid:%x;effective-uid:%x;effective-gid:%x;"
             "cputype:100000c;cpusubtype:0;ptrsize:8;ostype:%s;vendor:apple;endian:little;",
             proc::self_pid(), static_cast<int>(getppid()), static_cast<int>(getuid()),
             static_cast<int>(getgid()), static_cast<int>(geteuid()), static_cast<int>(getegid()),
             ostype_name());
}

int take_thread(std::string& p) {
  size_t k = p.find(";thread:");
  if (k == std::string::npos) return g_sel;
  int tid = static_cast<int>(num(p, nullptr, k + 8));
  p.resize(k);
  return tid;
}

std::map<uint64_t, std::vector<uint8_t>> g_saved_regs;
uint64_t g_save_id = 0;
std::map<uint64_t, uint64_t> g_allocs;

enum class After { Reply, Resume, Detach, Kill };

After handle(Io& io, std::string p, std::string& reply) {
  reply.clear();
  auto starts = [&](const char* s) { return p.compare(0, strlen(s), s) == 0; };
  if (p == "?") {
    reply = report_stop(0x11);
    return After::Reply;
  }
  if (starts("qSupported")) {
    reply = "PacketSize=20000;QStartNoAckMode+;QThreadSuffixSupported+;QListThreadsInStopReply+;"
            "vContSupported+;qXfer:features:read-";
    return After::Reply;
  }
  if (p == "QStartNoAckMode") {
    reply = "OK";
    io_send(io, reply);
    io.noack = true;
    reply = "\x01";
    return After::Reply;
  }
  if (p == "QThreadSuffixSupported" || p == "QListThreadsInStopReply" || starts("QEnableErrorStrings") ||
      starts("QSetDetachOnError") || p == "qSymbol::" || starts("QSetSTDIO") || starts("QLaunchArch")) {
    reply = "OK";
    return After::Reply;
  }
  if (p == "qHostInfo") {
    char hn[256] = "x86sim";
    gethostname(hn, sizeof hn);
    reply = "cputype:16777228;cpusubtype:0;ostype:macosx;vendor:apple;endian:little;ptrsize:8;hostname:" +
            hexstr(hn) + ";";
    if (identity::watch()) reply += "os_version:2.0;";
    else reply += "os_version:9.0;";
    return After::Reply;
  }
  if (p == "qProcessInfo") {
    reply = process_info();
    return After::Reply;
  }
  if (p == "qC") {
    reply = fmt("QC%x", g_sel);
    return After::Reply;
  }
  if (p == "qShlibInfoAddr") {
    uint64_t addr = 0, sz = 0;
    proc::dyld_info_of_pid(proc::self_pid(), &addr, &sz);
    reply = fmt("%lx", static_cast<unsigned long>(addr));
    return After::Reply;
  }
  if (starts("qRegisterInfo")) {
    reply = reg_info(static_cast<int>(num(p, nullptr, 13)));
    return After::Reply;
  }
  if (p == "qfThreadInfo") {
    std::lock_guard<std::mutex> l(g_thr_mu);
    reply = "m";
    auto all = threads_sorted();
    for (size_t i = 0; i < all.size(); ++i) reply += fmt("%s%x", i ? "," : "", all[i]->tid);
    if (all.empty()) reply = "l";
    return After::Reply;
  }
  if (p == "qsThreadInfo") {
    reply = "l";
    return After::Reply;
  }
  if (starts("qThreadStopInfo")) {
    std::lock_guard<std::mutex> l(g_thr_mu);
    ThreadState* t = find_thread(static_cast<int>(num(p, nullptr, 15)));
    reply = t ? stop_packet(*t) : "E10";
    return After::Reply;
  }
  if (starts("qThreadExtraInfo,")) {
    reply = hexstr(thread_name(static_cast<int>(num(p, nullptr, 17))));
    return After::Reply;
  }
  if (starts("qMemoryRegionInfo:")) {
    reply = region_info(num(p, nullptr, 18));
    return After::Reply;
  }
  if (p == "qMemoryRegionInfo") {
    reply = "OK";
    return After::Reply;
  }
  if (starts("qWatchpointSupportInfo")) {
    reply = "num:0;";
    return After::Reply;
  }
  if (starts("H")) {
    int tid = p.size() > 2 && p[2] != '-' ? static_cast<int>(num(p, nullptr, 2)) : 0;
    if (p[1] == 'g' && tid > 0) g_sel = tid;
    reply = "OK";
    return After::Reply;
  }
  if (starts("p") || starts("P") || starts("g") || starts("G") || starts("QSaveRegisterState") ||
      starts("QRestoreRegisterState")) {
    const int tid = take_thread(p);
    std::lock_guard<std::mutex> l(g_thr_mu);
    ThreadState* t = find_thread(tid);
    if (!t) {
      reply = "E10";
      return After::Reply;
    }
    uint8_t regs[kRegBytes];
    get_regs(*t, regs);
    if (p[0] == 'g') {
      reply = hexs(regs, kRegBytes);
    } else if (p[0] == 'p') {
      int n = static_cast<int>(num(p, nullptr, 1));
      reply = n < kNRegs ? hexs(regs + reg_off(n), reg_size(n)) : "E45";
    } else if (p[0] == 'G') {
      std::vector<uint8_t> v;
      if (!unhex(p.substr(1), v) || v.size() < static_cast<size_t>(kRegBytes)) {
        reply = "E11";
        return After::Reply;
      }
      set_regs(*t, v.data());
      reply = "OK";
    } else if (p[0] == 'P') {
      size_t eq = p.find('=');
      int n = static_cast<int>(num(p, nullptr, 1));
      std::vector<uint8_t> v;
      if (eq == std::string::npos || n >= kNRegs || !unhex(p.substr(eq + 1), v) ||
          v.size() != static_cast<size_t>(reg_size(n))) {
        reply = "E11";
        return After::Reply;
      }
      memcpy(regs + reg_off(n), v.data(), v.size());
      set_regs(*t, regs, n >= 34);
      reply = "OK";
    } else if (starts("QSaveRegisterState")) {
      g_saved_regs[++g_save_id].assign(regs, regs + kRegBytes);
      reply = fmt("%lx", static_cast<unsigned long>(g_save_id));
    } else {
      auto it = g_saved_regs.find(num(p, nullptr, 22));
      if (it == g_saved_regs.end()) {
        reply = "E12";
        return After::Reply;
      }
      set_regs(*t, it->second.data());
      g_saved_regs.erase(it);
      reply = "OK";
    }
    return After::Reply;
  }
  if (p[0] == 'm' || p[0] == 'x') {
    size_t c;
    uint64_t a = num(p, &c, 1);
    uint64_t n = c < p.size() && p[c] == ',' ? num(p, nullptr, c + 1) : 0;
    if (n == 0) {
      reply = p[0] == 'x' ? "OK" : "";
      return After::Reply;
    }
    n = std::min<uint64_t>(n, 0x10000);
    std::vector<uint8_t> b(n);
    size_t got = read_mem(a, b.data(), n);
    if (!got) {
      reply = "E08";
      return After::Reply;
    }
    if (p[0] == 'm') {
      reply = hexs(b.data(), got);
    } else {
      reply.reserve(got + 16);
      for (size_t i = 0; i < got; ++i) {
        const char ch = static_cast<char>(b[i]);
        if (ch == '#' || ch == '$' || ch == '}' || ch == '*') {
          reply += '}';
          reply += static_cast<char>(ch ^ 0x20);
        } else {
          reply += ch;
        }
      }
      if (reply.empty()) reply = "E08";
    }
    return After::Reply;
  }
  if (p[0] == 'M' || p[0] == 'X') {
    size_t c, colon = p.find(':');
    uint64_t a = num(p, &c, 1), n = num(p, nullptr, c + 1);
    if (colon == std::string::npos) {
      reply = "E11";
      return After::Reply;
    }
    std::vector<uint8_t> v;
    if (p[0] == 'M') {
      if (!unhex(p.substr(colon + 1), v)) {
        reply = "E11";
        return After::Reply;
      }
    } else {
      v.assign(p.begin() + colon + 1, p.end());
    }
    if (v.size() < n) {
      reply = "E11";
      return After::Reply;
    }
    reply = n == 0 || write_mem(a, v.data(), n) ? "OK" : "E09";
    return After::Reply;
  }
  if (starts("Z0,") || starts("z0,")) {
    uint64_t a = num(p, nullptr, 3);
    if (p[0] == 'Z') reply = bp_set(a) ? "OK" : "E0e";
    else {
      bp_clear(a);
      reply = "OK";
    }
    return After::Reply;
  }
  if (starts("_M")) {
    size_t c;
    uint64_t n = num(p, &c, 2);
    int prot = 0;
    for (size_t k = c + 1; k < p.size(); ++k)
      prot |= p[k] == 'r' ? PROT_READ : p[k] == 'w' ? PROT_WRITE : p[k] == 'x' ? PROT_EXEC : 0;
    void* m = mmap(nullptr, n, prot ? prot : PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) {
      reply = "E07";
      return After::Reply;
    }
    g_allocs[reinterpret_cast<uint64_t>(m)] = n;
    reply = fmt("%lx", static_cast<unsigned long>(reinterpret_cast<uint64_t>(m)));
    return After::Reply;
  }
  if (starts("_m")) {
    uint64_t a = num(p, nullptr, 2);
    auto it = g_allocs.find(a);
    if (it == g_allocs.end()) {
      reply = "E07";
      return After::Reply;
    }
    munmap(reinterpret_cast<void*>(a), it->second);
    g_allocs.erase(it);
    reply = "OK";
    return After::Reply;
  }
  if (p == "vCont?") {
    reply = "vCont;c;C;s;S";
    return After::Reply;
  }
  if (starts("vCont;") || p[0] == 'c' || p[0] == 'C' || p[0] == 's' || p[0] == 'S') {
    std::map<int, int> acts;
    int dflt = kHold;
    if (starts("vCont;")) {
      size_t i = 6;
      while (i < p.size()) {
        size_t e = p.find(';', i);
        std::string a = p.substr(i, e == std::string::npos ? std::string::npos : e - i);
        i = e == std::string::npos ? p.size() : e + 1;
        if (a.empty()) continue;
        const int act = (a[0] == 's' || a[0] == 'S') ? kStep : kCont;
        size_t colon = a.find(':');
        if (colon == std::string::npos) dflt = act;
        else acts[static_cast<int>(num(a, nullptr, colon + 1))] = act;
      }
    } else if (p[0] == 'c' || p[0] == 'C') {
      dflt = kCont;
    } else {
      acts[g_sel] = kStep;
    }
    resume(acts, dflt);
    return After::Resume;
  }
  if (p[0] == 'D') {
    reply = "OK";
    return After::Detach;
  }
  if (p[0] == 'k') return After::Kill;
  return After::Reply;
}

void detach() {
  bp_clear_all();
  g_on.store(0, std::memory_order_release);
  {
    std::lock_guard<std::mutex> l(g_thr_mu);
    for (ThreadState* t : g_threads) {
      t->action.store(kCont, std::memory_order_release);
      t->reason = kNone;
    }
  }
  g_stop.store(0, std::memory_order_release);
  wake_all();
}

void session(int fd) {
  Io io{fd, false, {}};
  g_session_fd.store(fd, std::memory_order_release);
  g_on.store(1, std::memory_order_release);
  stop_all();
  logf("debug: debugger attached");
  std::string p, reply;
  for (;;) {
    int r = io_get(io, p, -1);
    if (r < 0) break;
    if (r == 2) {
      reply = report_stop(0x11);
      io_send(io, reply);
      continue;
    }
    if (r == 0) continue;
    After a = handle(io, p, reply);
    if (a == After::Kill) {
      io_send(io, "X09");
      logf("debug: killed by the debugger");
      kill(getpid(), SIGKILL);
      for (;;) pause();
    }
    if (a == After::Detach) {
      io_send(io, reply);
      break;
    }
    if (a == After::Reply) {
      if (reply != "\x01" && !io_send(io, reply)) break;
      continue;
    }
    bool closed = false;
    for (;;) {
      pollfd pf[2] = {{fd, POLLIN, 0}, {g_evfd, POLLIN, 0}};
      if (io.in.empty() && poll(pf, 2, -1) < 0 && errno != EINTR) {
        closed = true;
        break;
      }
      if (!io.in.empty() || (pf[0].revents & (POLLIN | POLLHUP | POLLERR))) {
        int k = io_get(io, p, 0);
        if (k < 0) {
          closed = true;
          break;
        }
        if (k == 2) {
          stop_all();
          io_send(io, report_stop(0x11));
          break;
        }
      }
      if (pf[1].revents & POLLIN) {
        uint64_t v;
        if (read(g_evfd, &v, 8) != 8) {}
        stop_all();
        io_send(io, report_stop(0));
        break;
      }
    }
    if (closed) break;
  }
  g_session_fd.store(-1, std::memory_order_release);
  detach();
  logf("debug: debugger detached");
}

void* serve_thread(void* arg) {
  int lfd = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  for (;;) {
    int fd = accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR) continue;
      usleep(100000);
      continue;
    }
    session(fd);
    close(fd);
  }
  return nullptr;
}

std::string dbg_dir() {
  if (const char* d = getenv("X86SIM_A64_DEBUG_DIR"); d && *d) return d;
  return fmt("/run/user/%d", static_cast<int>(getuid()));
}

}  // namespace

void register_thread(ThreadState* st) {
  std::lock_guard<std::mutex> l(g_thr_mu);
  g_threads.push_back(st);
}

void unregister_thread(ThreadState* st) {
  std::lock_guard<std::mutex> l(g_thr_mu);
  auto it = std::find(g_threads.begin(), g_threads.end(), st);
  if (it != g_threads.end()) g_threads.erase(it);
}

void for_each_thread(const std::function<void(ThreadState*)>& f) {
  std::lock_guard<std::mutex> l(g_thr_mu);
  for (ThreadState* t : g_threads) f(t);
}

void set_step_skip(uint64_t pc) { t_skip = pc & kTbi; }

std::optional<uint32_t> read_code(uint64_t a) {
  a &= kTbi;
  if (a != t_skip) {
    for (int i = 0, n = g_bp_hi.load(std::memory_order_acquire); i < n; ++i)
      if (g_bp[i].load(std::memory_order_relaxed) == a) return 0xD4000001u | (kDbgSvc << 5);
  }
  return std::nullopt;
}

void on_breakpoint(ThreadState* st, uint64_t addr) {
  if (st->th) st->th->fast_uc.uc_mcontext.pc = addr;
  if (g_on.load(std::memory_order_acquire) && bp_active(addr & kTbi)) {
    report(*st, kBreakpoint, 5);
  } else {
    jit::invalidate(addr & kTbi, 4);
  }
}

void on_exception(ThreadState* st, int sig, uint64_t metype, uint64_t code, uint64_t sub) {
  if (!g_on.load(std::memory_order_acquire)) return;
  report(*st, kException, sig, metype, code, sub);
  point(st);
}

void point(ThreadState* st) {
  if (__builtin_expect(g_req.load(std::memory_order_acquire) != 0, 0)) check_request();
  if (!g_on.load(std::memory_order_acquire)) return;
  for (;;) {
    if (g_stop.load(std::memory_order_acquire) || st->action.load(std::memory_order_acquire) == kHold)
      park(*st);
    if (!g_on.load(std::memory_order_acquire)) return;
    if (st->action.load(std::memory_order_acquire) != kStep) return;
    st->action.store(kCont, std::memory_order_release);
    if (st->step && st->cpu) st->step(st->cpu);
    report(*st, kTrace, 5);
  }
}

void note_request_signal() { g_req.store(1, std::memory_order_release); }

void check_request() {
  if (!g_req.exchange(0, std::memory_order_acq_rel)) return;
  const char* udid = getenv("SIMULATOR_UDID");
  prof::check_request(dbg_dir().c_str(), udid && *udid ? udid : "none");
  char path[300];
  snprintf(path, sizeof path, "%s/x86sim-dbg-req-%s-%d", dbg_dir().c_str(),
           udid && *udid ? udid : "none", proc::self_pid());
  if (access(path, F_OK) != 0) return;
  unlink(path);
  start(false);
}

void start(bool wait) {
  bool exp = false;
  if (!g_started.compare_exchange_strong(exp, true)) return;
  const char* udid = getenv("SIMULATOR_UDID");
  char path[108];
  snprintf(path, sizeof path, "%s/x86sim-dbg-%s-%d.sock", dbg_dir().c_str(),
           udid && *udid ? udid : "none", proc::self_pid());
  snprintf(g_sock_path, sizeof g_sock_path, "%s", path);
  g_evfd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
  unlink(path);
  if (lfd < 0 || bind(lfd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || listen(lfd, 2) != 0) {
    logf("debug: cannot listen on %s: %s", path, strerror(errno));
    if (lfd >= 0) close(lfd);
    return;
  }
  g_sock_ready.store(true, std::memory_order_release);
  chmod(path, 0600);
  if (wait) {
    g_on.store(1, std::memory_order_release);
    g_stop.store(1, std::memory_order_release);
  }
  sigset_t all, old;
  sigfillset(&all);
  pthread_sigmask(SIG_SETMASK, &all, &old);
  pthread_t t;
  if (pthread_create(&t, nullptr, serve_thread, reinterpret_cast<void*>(static_cast<intptr_t>(lfd))) == 0) {
    pthread_detach(t);
  } else {
    close(lfd);
  }
  pthread_sigmask(SIG_SETMASK, &old, nullptr);
  logf("debug: listening on %s%s", path, wait ? " (waiting for the debugger)" : "");
}

void init_from_env(const char* const* envp) {
  const char* val = nullptr;
  if (envp) {
    for (int i = 0; envp[i]; ++i) {
      if (strncmp(envp[i], "X86SIM_A64_DEBUG=", 17) == 0) {
        val = envp[i] + 17;
        break;
      }
    }
  }
  if (!val) val = getenv("X86SIM_A64_DEBUG");
  if (!val || !*val || strcmp(val, "0") == 0) return;
  start(strcmp(val, "wait") == 0);
}

void reset_after_fork() {
  g_on.store(0, std::memory_order_relaxed);
  g_nbp.store(0, std::memory_order_relaxed);
  g_req.store(0, std::memory_order_relaxed);
  g_stop.store(0, std::memory_order_relaxed);
  g_started.store(false, std::memory_order_relaxed);
  g_session_fd.store(-1, std::memory_order_relaxed);
  g_bp_hi.store(0, std::memory_order_relaxed);
  for (auto& b : g_bp) b.store(0, std::memory_order_relaxed);
  g_evfd = -1;
  g_sock_ready.store(false, std::memory_order_relaxed);
  g_sock_path[0] = 0;
  new (&g_thr_mu) std::mutex();
  g_threads.clear();
  prof::reset_after_fork();
}

void exiting_status(int status) {
  if (g_sock_ready.exchange(false, std::memory_order_acq_rel)) unlink(g_sock_path);
  int fd = g_session_fd.load(std::memory_order_acquire);
  if (fd < 0) return;
  Io io{fd, true, {}};
  io_send(io, fmt("W%02x", status & 0xff));
}

void exiting_signal(int darwin_sig) {
  if (g_sock_ready.exchange(false, std::memory_order_acq_rel)) unlink(g_sock_path);
  int fd = g_session_fd.load(std::memory_order_acquire);
  if (fd < 0) return;
  Io io{fd, true, {}};
  io_send(io, fmt("X%02x", darwin_sig & 0xff));
}

}  // namespace idroid::gdbstub
