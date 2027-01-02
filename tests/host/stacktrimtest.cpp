// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of what a thread gives back before it sleeps (kernel/stack_trim.h): its stacks hold next to nothing after it, what its
// callers have on the stack stays, and signals that come all the while find their stack as they left it.
//   scripts/test-host.sh
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>

#include "../../kernel/stack_trim.h"

static int failures;
static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  failures += !ok;
}

// The pages of [a, b) that are this process's own, in KB
static long own_kb(uintptr_t a, uintptr_t b) {
  const int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  long n = 0;
  for (uintptr_t p = a / 4096; p < b / 4096; ++p) {
    uint64_t e = 0;
    if (pread(fd, &e, sizeof e, static_cast<off_t>(p * 8)) == sizeof e) n += (e >> 63) & (e >> 56);
  }
  close(fd);
  return n * 4;
}

static std::atomic<unsigned> g_signals{0}, g_bad{0};
static void handler(int) {
  volatile unsigned char use[12 << 10];
  const unsigned char v = static_cast<unsigned char>(++g_signals);
  for (size_t i = 0; i < sizeof use; i += 64) use[i] = v;
  for (size_t i = 0; i < sizeof use; i += 64)
    if (use[i] != v) ++g_bad;
}

__attribute__((noinline)) static int deep(int n) {
  volatile char use[4096];
  memset(const_cast<char*>(use), n, sizeof use);
  return n ? deep(n - 1) + use[n] : use[0];
}

static void* run(void* signals) {
  constexpr size_t kSize = 248 << 10;
  void* at = mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  stack_t ss{};
  ss.ss_sp = at;
  ss.ss_size = kSize;
  sigaltstack(&ss, nullptr);
  pthread_attr_t attr;
  void* low = nullptr;
  size_t size = 0;
  pthread_getattr_np(pthread_self(), &attr);
  pthread_attr_getstack(&attr, &low, &size);
  pthread_attr_destroy(&attr);
  const uintptr_t stack = reinterpret_cast<uintptr_t>(low), alt = reinterpret_cast<uintptr_t>(at);
  volatile unsigned kept[256];
  for (unsigned i = 0; i < 256; ++i) kept[i] = i * 7;
  const auto intact = [&] {
    for (unsigned i = 0; i < 256; ++i)
      if (kept[i] != i * 7) return false;
    return true;
  };
  static int lookups = 0;
  idroid::stack_trim::drop_lookups = [] { ++lookups; };
  deep(150);
  pthread_kill(pthread_self(), SIGUSR1);
  check(own_kb(stack, stack + size) >= 600 && own_kb(alt, alt + kSize) >= 12, "both stacks were used");
  idroid::stack_trim::t_used = true;
  idroid::stack_trim::trim();
  const long host = own_kb(stack, stack + size), sig = own_kb(alt, alt + kSize);
  printf("   after the trim: %ld KB of the stack, %ld KB of the signal stack\n", host, sig);
  check(host <= 20 && sig == 0, "they are given back");
  check(intact() && lookups == 1 && !idroid::stack_trim::t_used, "what the callers have stays");
  // now with another thread's signals at any moment
  static_cast<std::atomic<int>*>(signals)->store(1);
  const unsigned before = g_signals;
  for (int i = 0; i < 20000 || g_signals < before + 2000; ++i) {
    if (i % 16 == 0) deep(20);
    idroid::stack_trim::trim();
  }
  static_cast<std::atomic<int>*>(signals)->store(2);
  check(intact() && g_bad == 0, "and with signals all the while");
  return nullptr;
}

int main() {
  struct sigaction sa{};
  sa.sa_handler = handler;
  sa.sa_flags = SA_ONSTACK | SA_RESTART;
  sigaction(SIGUSR1, &sa, nullptr);
  std::atomic<int> signals{0};
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 4 << 20);
  pthread_t t;
  if (pthread_create(&t, &attr, run, &signals) != 0) return perror("pthread_create"), 1;
  while (signals != 2) {
    if (signals == 1) pthread_kill(t, SIGUSR1);
    usleep(20);
  }
  pthread_join(t, nullptr);
  printf("%u signals\n", g_signals.load());
  return failures != 0;
}
