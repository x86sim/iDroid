// SPDX-License-Identifier: GPL-3.0-or-later

// x86sim profile: a sampling CPU profiler of a guest process, asked for as the debugger is (gdbstub.cpp): a file
// <debug dir>/x86sim-prof-req-<UDID>-<pid> ("start <period us> <max s> <output>" or "stop") and the tool's SIGUSR1.
// x86sim's own translator has the same one (linux/arm64jit/prof.cpp), and the file it writes is the same: x86sim's
// profile.rs puts the names in.
//
// One perf_event_open task-clock counter per guest thread (user mode, allowed at perf_event_paranoid 2 for one's own
// threads): a thread is sampled once per period of its CPU time, with the exact host instruction. A thread of its own
// reads the counters and, at each sample, the guest's pc, lr and frame-pointer chain. At the end each host address
// becomes the guest block it belongs to, or stays the kernel's.
//
//   X86SIMPROF 1 / P <pid> <exe> / M perf <period us> / U <udid>
//   S <time ns> <tid> <host ip> <-1 guest code | 0 in the kernel> <guest pc> <lr> <return addresses...>
//   B <host ip> <guest block>   H <host ip> <object>   N 0 <name>   T <tid> <name>   I <mach header> <path>   E <samples> <lost>
#include "prof.h"

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <linux/perf_event.h>
#include <memory>
#include <poll.h>
#include <pthread.h>
#include <set>
#include <signal.h>
#include <string>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#include "gdbstub.h"
#include "kcdata.h"
#include "log.h"
#include "proc.h"

extern "C" const char __executable_start, etext;  // (the linker's: ikernel's own code, which dladdr does not know)

namespace idroid::prof {
namespace {
std::atomic<bool> g_active{false}, g_stop{false};

struct Config {
  uint32_t period_us = 1000, max_s = 600;
  char out[PATH_MAX] = "";
};

constexpr size_t kRingPages = 16;  // data pages of a thread's counter (a power of two)

struct Counter {
  int tid = 0, fd = -1;
  uint8_t* ring = nullptr;
  bool live = true;
};

uint64_t now_ns() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return static_cast<uint64_t>(t.tv_sec) * 1000000000 + t.tv_nsec;
}

struct Session {
  Config c;
  FILE* f = nullptr;
  const size_t page = sysconf(_SC_PAGESIZE);
  std::vector<Counter> counters;
  std::set<uint64_t> ips;
  std::set<int> tids;
  uint64_t samples = 0, lost = 0;
  int refused = 0;

  size_t ring_size() const { return (1 + kRingPages) * page; }

  void open(int tid) {
    perf_event_attr a{};
    a.size = sizeof a;
    a.type = PERF_TYPE_SOFTWARE;
    a.config = PERF_COUNT_SW_TASK_CLOCK;
    a.sample_period = uint64_t{c.period_us} * 1000;
    a.sample_type = PERF_SAMPLE_IP | PERF_SAMPLE_TID | PERF_SAMPLE_TIME;
    a.exclude_kernel = a.exclude_hv = 1;
    a.wakeup_events = 1;
    a.use_clockid = 1;
    a.clockid = CLOCK_MONOTONIC;
    const int fd = static_cast<int>(syscall(SYS_perf_event_open, &a, tid, -1, -1, PERF_FLAG_FD_CLOEXEC));
    void* m = fd < 0 ? MAP_FAILED : mmap(nullptr, ring_size(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
      refused = errno;
      if (fd >= 0) ::close(fd);
      return;
    }
    counters.push_back({tid, fd, static_cast<uint8_t*>(m)});
  }

  void close(const Counter& k) {
    munmap(k.ring, ring_size());
    ::close(k.fd);
  }

  // New threads get a counter, those gone lose theirs.
  void refresh() {
    for (Counter& k : counters) k.live = false;
    std::vector<int> fresh;
    gdbstub::for_each_thread([&](gdbstub::ThreadState* t) {
      for (Counter& k : counters)
        if (k.tid == t->tid) {
          k.live = true;
          return;
        }
      fresh.push_back(t->tid);
    });
    for (int tid : fresh) open(tid);
    std::erase_if(counters, [&](const Counter& k) {
      if (!k.live) close(k);
      return !k.live;
    });
  }

  void sample(uint64_t time, int tid, uint64_t ip, const Registers* r) {
    fprintf(f, "S %llu %d %llx", (unsigned long long)time, tid, (unsigned long long)ip);
    if (r) {
      fprintf(f, " %d %llx %llx", r->in_guest ? -1 : 0, (unsigned long long)r->pc, (unsigned long long)r->lr);
      uint64_t chain[160];
      const uint32_t n = kcdata::frame_chain(r->fp, chain, 160);
      for (uint32_t i = 0; i < n; ++i) fprintf(f, " %llx", (unsigned long long)chain[i]);
    } else {
      fputs(" -2", f);
    }
    fputc('\n', f);
    ips.insert(ip);
    tids.insert(tid);
    ++samples;
  }

  void drain(Counter& k) {
    auto* mp = reinterpret_cast<perf_event_mmap_page*>(k.ring);
    const uint64_t head = __atomic_load_n(&mp->data_head, __ATOMIC_ACQUIRE), size = kRingPages * page;
    uint64_t tail = mp->data_tail;
    if (tail == head) return;
    Registers regs;
    const bool known = registers_of(k.tid, &regs);
    while (tail < head) {
      uint8_t rec[64];
      auto copy = [&](size_t n) {
        for (size_t i = 0; i < n; ++i) rec[i] = k.ring[page + (tail + i) % size];
      };
      copy(sizeof(perf_event_header));
      perf_event_header h;
      memcpy(&h, rec, sizeof h);
      if (h.size < sizeof h) break;
      copy(h.size < sizeof rec ? h.size : sizeof rec);
      tail += h.size;
      uint64_t v[3];
      memcpy(v, rec + sizeof h, sizeof v);
      if (h.type == PERF_RECORD_SAMPLE) sample(v[2], k.tid, v[0], known ? &regs : nullptr);
      if (h.type == PERF_RECORD_LOST) lost += v[1];
    }
    __atomic_store_n(&mp->data_tail, head, __ATOMIC_RELEASE);
  }

  static bool registers_of(int tid, Registers* out) {
    bool found = false;
    gdbstub::for_each_thread([&](gdbstub::ThreadState* t) {
      if (t->tid == tid) found = read_registers(t->cpu, out);
    });
    return found;
  }

  void run() {
    const std::string part = std::string(c.out) + ".part";
    f = fopen(part.c_str(), "w");
    if (!f) {
      logf("profile: %s: %s", part.c_str(), strerror(errno));
      return;
    }
    refresh();
    logf("profile: %zu threads into %s", counters.size(), c.out);
    const char* udid = getenv("SIMULATOR_UDID");
    char exe[path::kMax] = "?";
    proc::path_of(proc::self_pid(), exe, sizeof exe);
    fprintf(f, "X86SIMPROF 1\nP %d %s\nM perf %u\nU %s\n", proc::self_pid(), exe, c.period_us, udid ? udid : "-");
    if (counters.empty()) fprintf(f, "W perf_event_open: %s\n", strerror(refused));
    fflush(f);
    const uint64_t t0 = now_ns();
    uint64_t looked = t0;
    std::vector<pollfd> fds;
    while (!g_stop.load() && now_ns() - t0 < uint64_t{c.max_s} * 1000000000 && ftell(f) < (512l << 20)) {
      fds.clear();
      for (const Counter& k : counters) fds.push_back({k.fd, POLLIN, 0});
      poll(fds.data(), fds.size(), 20);
      for (Counter& k : counters) drain(k);
      if (now_ns() - looked > 20000000) {
        refresh();
        looked = now_ns();
      }
    }
    for (const Counter& k : counters) close(k);
    for (uint64_t ip : ips) {
      uint64_t block = 0;
      gdbstub::for_each_thread([&](gdbstub::ThreadState* t) {
        if (!block) block = block_at(t->cpu, ip);
      });
      Dl_info di{};
      const char* at = reinterpret_cast<const char*>(ip);
      if (block) fprintf(f, "B %llx %llx\n", (unsigned long long)ip, (unsigned long long)block);
      else if (at >= &__executable_start && at < &etext) fprintf(f, "H %llx ikernel\n", (unsigned long long)ip);
      else fprintf(f, "H %llx %s\n", (unsigned long long)ip, dladdr(at, &di) && di.dli_fname ? di.dli_fname : "anon");
    }
    fputs("N 0 kernel (ikernel)\n", f);
    for (int tid : tids) {
      char path[64], name[32] = "-";
      snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
      if (FILE* n = fopen(path, "r")) {
        if (fgets(name, sizeof name, n)) name[strcspn(name, "\n")] = 0;
        fclose(n);
      }
      fprintf(f, "T %d %s\n", tid, tid == getpid() ? "main" : name);
    }
    kcdata::for_each_image([](uint64_t header, const char* path, void* p) {
      fprintf(static_cast<FILE*>(p), "I %llx %s\n", (unsigned long long)header, path);
    }, f);
    fprintf(f, "E %llu %llu\n", (unsigned long long)samples, (unsigned long long)lost);
    if (fclose(f) == 0) rename(part.c_str(), c.out);
    else unlink(part.c_str());
  }
};
}  // namespace

bool check_request(const char* dir, const char* udid) {
  char path[300], req[PATH_MAX + 64] = "";
  snprintf(path, sizeof path, "%s/x86sim-prof-req-%s-%d", dir, udid, proc::self_pid());
  FILE* f = fopen(path, "r");
  if (!f) return false;
  req[fread(req, 1, sizeof req - 1, f)] = 0;
  fclose(f);
  unlink(path);
  auto s = std::make_unique<Session>();
  if (!strncmp(req, "stop", 4)) {
    g_stop = true;
  } else if (sscanf(req, "start %u %u %4095[^\n]", &s->c.period_us, &s->c.max_s, s->c.out) == 3 && s->c.out[0] == '/') {
    if (g_active.exchange(true)) return true;  // one at a time
    g_stop = false;
    if (s->c.period_us < 100) s->c.period_us = 100;
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    pthread_t t;
    if (pthread_create(&t, nullptr, [](void* p) -> void* {
          std::unique_ptr<Session>(static_cast<Session*>(p))->run();
          g_active = false;
          return nullptr;
        }, s.get()) == 0) {
      pthread_detach(t);
      s.release();
    } else {
      g_active = false;
    }
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
  }
  return true;
}

void reset_after_fork() {
  g_active = false;
  g_stop = false;
}
}  // namespace idroid::prof
