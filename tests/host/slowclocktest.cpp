// SPDX-License-Identifier: GPL-3.0-or-later

// The phone's clock (kernel/slow_clock.h) against the host's, at half speed: reads, and each kind of wait.
// With W the --wrap options of CMakeLists.txt's slow_clock part, one for each call:
//   clang++ -std=c++20 -static $W kernel/slow_clock.cpp tests/host/slowclocktest.cpp -o build/slowclocktest
#include <linux/futex.h>
#include <poll.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include "../../kernel/slow_clock.h"

extern "C" int __real_clock_gettime(clockid_t, timespec*);

namespace {

double phone(clockid_t id) {
  timespec t;
  clock_gettime(id, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}
double host(clockid_t id) {
  timespec t;
  __real_clock_gettime(id, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}
int failed = 0;
void near(const char* what, double is, double want, double most) {
  const bool ok = is >= want - 0.0005 && is <= want + most;
  if (!ok) ++failed;
  printf("%s %s: %.4f, want %.4f\n", ok ? "ok  " : "FAIL", what, is, want);
}
// `wait` takes 20 ms of the phone's time: at half speed 40 ms of the host's
template <class F>
void waits(const char* what, F wait) {
  const double h = host(CLOCK_MONOTONIC), p = phone(CLOCK_MONOTONIC);
  wait();
  near(what, host(CLOCK_MONOTONIC) - h, 0.040, 0.020);
  near("  on the phone", phone(CLOCK_MONOTONIC) - p, 0.020, 0.010);
}

}  // namespace

int main() {
  char path[] = "/tmp/slowclock.XXXXXX";
  const int fd = mkstemp(path);
  // half speed from now on, with a second of lag
  const int64_t start = static_cast<int64_t>(host(CLOCK_MONOTONIC) * 1e9), one = 1 << 20;
  const int64_t words[14] = {0x314b434f4c433436, 0, 0, 0, one, start, 1000000000, one / 2};
  if (write(fd, words, sizeof words) != sizeof words || !idroid::slow_clock::open(path)) return 2;
  unlink(path);
  for (clockid_t id : {CLOCK_MONOTONIC, CLOCK_REALTIME, CLOCK_BOOTTIME, CLOCK_MONOTONIC_RAW}) near("behind", host(id) - phone(id), 1.0, 0.1);
  const double date = phone(CLOCK_REALTIME);
  timeval tv;
  gettimeofday(&tv, nullptr);
  near("gettimeofday", tv.tv_sec + tv.tv_usec / 1e6, date, 0.01);
  near("CPU time is the host's", phone(CLOCK_PROCESS_CPUTIME_ID) - host(CLOCK_PROCESS_CPUTIME_ID), 0, 0.001);

  const timespec ms20 = {0, 20000000};
  waits("nanosleep", [&] { nanosleep(&ms20, nullptr); });
  waits("usleep", [] { usleep(20000); });
  waits("poll", [] { poll(nullptr, 0, 20); });
  waits("ppoll", [&] { ppoll(nullptr, 0, &ms20, nullptr); });
  waits("futex", [&] {
    uint32_t word = 0;
    if (syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, &ms20, nullptr, 0) != -1 || errno != ETIMEDOUT) near("futex's answer", 1, 0, 0);
  });
  waits("condition variable", [] {
    std::mutex m;
    std::condition_variable c;
    std::unique_lock<std::mutex> l(m);
    c.wait_for(l, std::chrono::milliseconds(20), [] { return false; });
  });
  timespec out;
  near("a cancellable wait", idroid::slow_clock::span(&ms20, &out)->tv_nsec / 1e9, 0.040, 0.001);
  return failed != 0;
}
