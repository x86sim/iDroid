// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>

namespace idroid {
struct ThreadHost;
}

namespace idroid::gdbstub {

// Software breakpoint SVC immediate (iOS only uses svc #0x80).
constexpr uint32_t kDbgSvc = 0xffe0;
// sigqueue value sent by x86sim debug / hostlink 'IDDB' so a runtime attach is never
// mistaken for a guest SIGUSR1.
constexpr int kToolSigValue = 0x78367331;  // "x6s1"

struct ThreadState {
  int tid = 0;
  ThreadHost* th = nullptr;
  volatile int* in_run = nullptr;
  void (*halt)(void*) = nullptr;
  void (*step)(void*) = nullptr;
  void* cpu = nullptr;
  std::atomic<int> parked{0};
  std::atomic<int> action{0};
  int reason = 0;
  int sig = 0;
  bool reported = false;
  uint64_t metype = 0, code = 0, sub = 0;
};

extern std::atomic<int> g_on;
extern std::atomic<int> g_nbp;
extern std::atomic<int> g_req;

inline bool active() { return g_on.load(std::memory_order_acquire) != 0; }
inline bool has_breakpoints() { return g_nbp.load(std::memory_order_acquire) != 0; }
inline bool request_pending() { return g_req.load(std::memory_order_acquire) != 0; }
inline bool pending_or_active() {
  return (g_on.load(std::memory_order_acquire) | g_req.load(std::memory_order_acquire)) != 0;
}

// Called from jit.cpp: thread registration, code fetch, breakpoints, safepoints, exceptions.
void register_thread(ThreadState* st);
void unregister_thread(ThreadState* st);
// Every guest thread, with the list held: none goes meanwhile.
void for_each_thread(const std::function<void(ThreadState*)>& f);
std::optional<uint32_t> read_code(uint64_t a);
void set_step_skip(uint64_t pc);
void on_breakpoint(ThreadState* st, uint64_t addr);
void on_exception(ThreadState* st, int sig, uint64_t metype, uint64_t code, uint64_t sub);
void point(ThreadState* st);

// Signal handler / startup / fork / exit hooks.
void note_request_signal();
void check_request();
inline void poll_request() {
  if (__builtin_expect(request_pending(), 0)) check_request();
}
void start(bool wait);
void init_from_env(const char* const* envp);
void reset_after_fork();
void exiting_status(int status);
void exiting_signal(int darwin_sig);

}  // namespace idroid::gdbstub
