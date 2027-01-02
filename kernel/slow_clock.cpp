// SPDX-License-Identifier: GPL-3.0-or-later

#include "arch.h"
#include "stack_trim.h"
#include "slow_clock.h"

#include "pthread_cancel.h"

#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstdint>

extern "C" {
int __real_clock_gettime(clockid_t, timespec*);
int __real_setitimer(int, const itimerval*, itimerval*);
int __real_nanosleep(const timespec*, timespec*);
int __real_ppoll(pollfd*, nfds_t, const timespec*, const sigset_t*);
int __real_pthread_cond_timedwait(pthread_cond_t*, pthread_mutex_t*, const timespec*);
int __real_pthread_cond_clockwait(pthread_cond_t*, pthread_mutex_t*, clockid_t, const timespec*);
long __real_syscall(long, ...);
}

namespace idroid::slow_clock {
namespace {

using i128 = __int128;
constexpr int64_t kSec = 1000000000;
constexpr int64_t kOne = 1 << 20;
constexpr int64_t kFar = int64_t{1} << 60;  // 36 years: "never", left as it is
constexpr uint64_t kMagic = 0x314b434f4c433436;  // "64CLOCK1"

struct Stretch {
  int64_t start, lag, speed;  // from `start` (CLOCK_MONOTONIC ns), the lag there, the speed * kOne
  int64_t lag_at(int64_t n) const { return lag + static_cast<int64_t>(static_cast<i128>(n - start) * (kOne - speed) >> 20); }
  int64_t shown(int64_t n) const { return n - lag_at(n); }
};
struct Pair {
  Stretch before, now;
  const Stretch& at(int64_t n) const { return n >= now.start ? now : before; }
};
struct File {
  uint64_t magic;
  std::atomic<uint64_t> cur;
  std::atomic<int64_t> pairs[2][6];
};

const File* g_file = nullptr;

int64_t ns_of(const timespec& t) { return t.tv_sec * kSec + t.tv_nsec; }
timespec ts_of(int64_t n) { return {static_cast<time_t>(n / kSec), static_cast<long>(n % kSec)}; }
bool sane(const timespec& t) { return t.tv_sec >= 0 && t.tv_sec < kFar / kSec && t.tv_nsec >= 0 && t.tv_nsec < kSec; }

int64_t host(clockid_t id) {
  timespec t;
  __real_clock_gettime(id, &t);
  return ns_of(t);
}

Pair pair() {
  for (;;) {
    const uint64_t c = g_file->cur.load(std::memory_order_acquire);
    int64_t w[6];
    for (int i = 0; i < 6; ++i) w[i] = g_file->pairs[c & 1][i].load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (g_file->cur.load(std::memory_order_relaxed) == c) return {{w[0], w[1], w[2]}, {w[3], w[4], w[5]}};
  }
}

int64_t phone(int64_t n) { return pair().at(n).shown(n); }
int64_t phone_now() { return phone(host(CLOCK_MONOTONIC)); }

// The host's CLOCK_MONOTONIC when the phone's shows `d`; now if it has.
int64_t host_at(int64_t d) {
  const int64_t n = host(CLOCK_MONOTONIC);
  const Pair p = pair();
  if (d <= p.at(n).shown(n)) return n;
  const Stretch& s = n >= p.now.start || d > p.now.shown(p.now.start) ? p.now : p.before;
  return s.start + static_cast<int64_t>((static_cast<i128>(d - s.shown(s.start)) * kOne + s.speed - 1) / s.speed);
}
int64_t left(int64_t end) { return std::max<int64_t>(host_at(end) - host(CLOCK_MONOTONIC), 0); }

bool counts_time(clockid_t id) {
  return id == CLOCK_MONOTONIC || id == CLOCK_REALTIME || id == CLOCK_BOOTTIME || id == CLOCK_MONOTONIC_RAW ||
         id == CLOCK_MONOTONIC_COARSE || id == CLOCK_REALTIME_COARSE;
}

// Waits `*ts` of the phone's time with `once(host's timespec)`, which says whether it timed out. The phone may be slowed
// meanwhile: then it waits again, as no wait may end early.
template <class Once>
void wait(const timespec& ts, Once once) {
  const int64_t end = phone_now() + ns_of(ts);
  do {
    const timespec t = ts_of(left(end));
    if (!once(&t)) return;
  } while (phone_now() < end);
}

bool stretched(const timespec* ts) { return g_file && ts && sane(*ts) && ns_of(*ts) != 0; }

}  // namespace

bool open(const char* path) {
  const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st;
  void* m = fstat(fd, &st) == 0 && st.st_size >= static_cast<off_t>(sizeof(File))
                ? mmap(nullptr, sizeof(File), PROT_READ, MAP_SHARED, fd, 0)
                : MAP_FAILED;
  close(fd);
  if (m == MAP_FAILED) return false;
  const auto* f = static_cast<const File*>(m);
  if (f->magic != kMagic) {
    munmap(m, sizeof(File));
    errno = EINVAL;
    return false;
  }
  g_file = f;
  g_in_use = true;
  pthread_cancel::g_host_timeout = span;
  return true;
}

const timespec* span(const timespec* ts, timespec* out) {
  if (!stretched(ts)) return ts;
  *out = ts_of(left(phone_now() + ns_of(*ts)));
  return out;
}

}  // namespace idroid::slow_clock

using namespace idroid::slow_clock;

extern "C" {

int __wrap_clock_gettime(clockid_t id, timespec* ts) {
  const int r = __real_clock_gettime(id, ts);
  if (g_file && r == 0 && counts_time(id)) {
    const int64_t n = host(CLOCK_MONOTONIC);
    *ts = ts_of(ns_of(*ts) - pair().at(n).lag_at(n));
  }
  return r;
}

int __wrap_gettimeofday(timeval* tv, void*) {
  timespec ts;
  __wrap_clock_gettime(CLOCK_REALTIME, &ts);
  *tv = {ts.tv_sec, static_cast<suseconds_t>(ts.tv_nsec / 1000)};
  return 0;
}

time_t __wrap_time(time_t* out) {
  timespec ts;
  __wrap_clock_gettime(CLOCK_REALTIME, &ts);
  if (out) *out = ts.tv_sec;
  return ts.tv_sec;
}

int __wrap_setitimer(int which, const itimerval* next, itimerval* old) {
  if (!g_file || which != ITIMER_REAL) return __real_setitimer(which, next, old);
  itimerval host_next{};
  if (next) {
    const auto stretch = [](const timeval& v) {
      const int64_t us = v.tv_sec * 1000000 + v.tv_usec, t = us ? (left(phone_now() + us * 1000) + 999) / 1000 : 0;
      return timeval{t / 1000000, t % 1000000};
    };
    host_next = {stretch(next->it_interval), stretch(next->it_value)};
  }
  const int r = __real_setitimer(which, next ? &host_next : nullptr, old);
  if (r == 0 && old) {
    const int64_t n = host(CLOCK_MONOTONIC), at = phone(n);
    for (timeval* v : {&old->it_interval, &old->it_value}) {
      const int64_t us = (phone(n + v->tv_sec * kSec + v->tv_usec * 1000) - at + 999) / 1000;
      *v = {us / 1000000, us % 1000000};
    }
  }
  return r;
}

int __wrap_nanosleep(const timespec* ts, timespec* rem) {
  if (!stretched(ts)) return __real_nanosleep(ts, rem);
  const int64_t end = phone_now() + ns_of(*ts);
  int r = 0;
  wait(*ts, [&](const timespec* t) { return (r = __real_nanosleep(t, nullptr)) == 0; });
  if (r < 0 && rem) *rem = ts_of(std::max<int64_t>(end - phone_now(), 0));
  return r;
}

int __wrap_usleep(useconds_t us) {
  const timespec ts = ts_of(static_cast<int64_t>(us) * 1000);
  return __wrap_nanosleep(&ts, nullptr);
}

int __wrap_ppoll(pollfd* fds, nfds_t n, const timespec* ts, const sigset_t* mask) {
  if (!stretched(ts)) return __real_ppoll(fds, n, ts, mask);
  int r = 0;
  wait(*ts, [&](const timespec* t) { return (r = __real_ppoll(fds, n, t, mask)) == 0; });
  return r;
}

int __wrap_poll(pollfd* fds, nfds_t n, int ms) {
  const timespec ts = ts_of(static_cast<int64_t>(ms) * 1000000);
  return __wrap_ppoll(fds, n, ms < 0 ? nullptr : &ts, nullptr);
}

// A condition's deadline is a moment of `id`. One that passes early (the phone was slowed meanwhile) is a wake without a
// signal, which its waiters expect.
int __wrap_pthread_cond_clockwait(pthread_cond_t* c, pthread_mutex_t* m, clockid_t id, const timespec* until) {
  if (!g_file || !until || !sane(*until)) return __real_pthread_cond_clockwait(c, m, id, until);
  timespec now;
  __wrap_clock_gettime(id, &now);
  const int64_t rest = ns_of(*until) - ns_of(now);
  const timespec t = ts_of(host(id) + (rest > 0 ? left(phone_now() + rest) : 0));
  const int r = __real_pthread_cond_clockwait(c, m, id, &t);
  __wrap_clock_gettime(id, &now);
  return r == ETIMEDOUT && ns_of(now) < ns_of(*until) ? 0 : r;
}

int __wrap_pthread_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m, const timespec* until) {
  return g_file ? __wrap_pthread_cond_clockwait(c, m, CLOCK_REALTIME, until) : __real_pthread_cond_timedwait(c, m, until);
}

long __wrap_syscall(long number, ...) {
  va_list ap;
  va_start(ap, number);
  long a[6];
  for (long& v : a) v = va_arg(ap, long);
  va_end(ap);
  const auto call = [&](long timeout) { return __real_syscall(number, a[0], a[1], a[2], timeout, a[4], a[5]); };
  const auto* ts = reinterpret_cast<const timespec*>(a[3]);
  if (number != SYS_futex || (a[1] & FUTEX_CMD_MASK) != FUTEX_WAIT) return call(a[3]);
#if IDROID_JIT
  // Nearly every thread sleeps here. One that translated code since and sleeps for a second gives back what that took of
  // its stack (a wait that is shorter, or for a stretched time, goes as ever).
  if (idroid::stack_trim::t_deep && (!ts || ts->tv_sec >= 2) && !stretched(ts)) {
    const timespec second{1, 0};
    const long r = call(reinterpret_cast<long>(&second));
    if (r >= 0 || errno != ETIMEDOUT) return r;
    idroid::stack_trim::trim();
    if (!ts) return call(0);
    const timespec rest{ts->tv_sec - 1, ts->tv_nsec};
    return call(reinterpret_cast<long>(&rest));
  }
#endif
  if (!stretched(ts)) return call(a[3]);
  long r = 0;
  wait(*ts, [&](const timespec* t) { return (r = call(reinterpret_cast<long>(t))) < 0 && errno == ETIMEDOUT; });
  return r;
}

}  // extern "C"
