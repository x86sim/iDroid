# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify workqueue worker teardown in kernel/threads.cpp::bsdthread_terminate(), and that an idle one ends."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
THREADS_CPP = ROOT / "kernel" / "threads.cpp"


def extract_brace_block(src: str, header_pattern: str) -> str:
    match = re.search(header_pattern, src)
    if not match:
        raise AssertionError(f"Could not find {header_pattern!r} in {THREADS_CPP}")
    brace = src.index("{", match.start())
    depth = 0
    for idx in range(brace, len(src)):
        if src[idx] == "{":
            depth += 1
        elif src[idx] == "}":
            depth -= 1
            if depth == 0:
                end = idx + 1
                if end < len(src) and src[end] == ";":
                    end += 1
                return src[match.start() : end]
    raise AssertionError(f"Unclosed block for {header_pattern!r}")


def find_cxx() -> str:
    for name in ("c++", "g++", "clang++"):
        path = shutil.which(name)
        if path:
            return path
    raise unittest.SkipTest("No C++ compiler available")


def build_harness(worker_def: str, wake_batch_def: str, finish_def: str, leave_def: str) -> str:
    return f"""// SPDX-License-Identifier: GPL-3.0-or-later
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <sched.h>
#include <thread>

struct Request {{
  uint32_t upcall_flags = 0;
  uint64_t wl_id = 0;
  uint32_t sched_qos = 0;
}};

struct Lock {{
  std::mutex m;
}};

struct Hold {{
  std::lock_guard<std::mutex> g;
  explicit Hold(Lock& l) : g(l.m) {{}}
}};

constexpr int FUTEX_WAKE_PRIVATE = 1;
static std::atomic<int> g_futex_wakes{{0}};
static std::atomic<bool> g_lock_held_during_kevent{{false}};
static std::atomic<int> g_kevent_pending_calls{{0}};
static std::atomic<int> g_kevent_request_calls{{0}};
static std::atomic<int> g_wake_pending_calls{{0}};
static bool g_kevent_pending_value = false;

static void futex(std::atomic<uint32_t>* addr, int op, int val) {{
  (void)op;
  (void)val;
  // Touch the wake word just like SYS_futex so ASan/LSan or concurrent deletion fails fast.
  (void)addr->load(std::memory_order_acquire);
  g_futex_wakes.fetch_add(1, std::memory_order_relaxed);
}}

{worker_def}

{wake_batch_def}

static Lock g_wq_lock;
static int g_nworkers = 0;
static int g_constrained = 0;
static std::atomic<int> g_active_constrained{{0}};
static std::atomic<int> g_npending_atomic{{0}};
static std::atomic<bool> g_manager_busy{{false}};
static thread_local bool t_constrained_worker = false;

namespace kevent {{
static bool workq_pending(bool manager) {{
  (void)manager;
  g_kevent_pending_calls.fetch_add(1, std::memory_order_relaxed);
  if (!g_wq_lock.m.try_lock()) {{
    g_lock_held_during_kevent.store(true, std::memory_order_relaxed);
  }} else {{
    g_wq_lock.m.unlock();
  }}
  return g_kevent_pending_value;
}}
}}  // namespace kevent

static void kevent_request(bool manager) {{
  (void)manager;
  g_kevent_request_calls.fetch_add(1, std::memory_order_relaxed);
}}

static void wake_pending_after_block() {{
  g_wake_pending_calls.fetch_add(1, std::memory_order_relaxed);
}}

{finish_def}

static Worker* g_idle = nullptr;
{leave_def}

static void reset_state() {{
  g_nworkers = 0;
  g_constrained = 0;
  g_active_constrained.store(0);
  g_npending_atomic.store(0);
  g_manager_busy.store(false);
  t_constrained_worker = false;
  g_futex_wakes.store(0);
  g_lock_held_during_kevent.store(false);
  g_kevent_pending_calls.store(0);
  g_kevent_request_calls.store(0);
  g_wake_pending_calls.store(0);
  g_kevent_pending_value = false;
}}

int main() {{
  // 1. Constrained worker exit releases g_nworkers, g_constrained, g_active_constrained, and wakes pending work.
  reset_state();
  g_nworkers = 512;
  g_constrained = 1;
  g_active_constrained.store(1);
  g_npending_atomic.store(1);
  t_constrained_worker = true;
  auto* wc = new Worker{{}};
  wc->constrained = true;
  wc->blocked = false;
  finish_exiting_worker(wc);
  assert(g_nworkers == 511);
  assert(g_constrained == 0);
  assert(g_active_constrained.load() == 0);
  assert(!t_constrained_worker);
  assert(g_wake_pending_calls.load() == 1);

  // 2. Non-constrained blocked/overcommit worker exit still releases g_nworkers and wakes overflow waiters.
  reset_state();
  g_nworkers = 512;
  g_npending_atomic.store(2);
  auto* wo = new Worker{{}};
  wo->constrained = false;
  finish_exiting_worker(wo);
  assert(g_nworkers == 511);
  assert(g_wake_pending_calls.load() == 1);

  // 3. Constrained worker marked blocked does not double-decrement g_active_constrained.
  reset_state();
  g_nworkers = 4;
  g_constrained = 2;
  g_active_constrained.store(1);
  auto* wb = new Worker{{}};
  wb->constrained = true;
  wb->blocked = true;
  finish_exiting_worker(wb);
  assert(g_nworkers == 3);
  assert(g_constrained == 1);
  assert(g_active_constrained.load() == 1);

  // 4. Exiting event manager releases g_manager_busy outside g_wq_lock and re-requests pending manager work.
  reset_state();
  g_nworkers = 10;
  g_manager_busy.store(true);
  g_kevent_pending_value = true;
  auto* wm = new Worker{{}};
  wm->serving_wl = ~0ull;
  wm->is_manager = true;
  finish_exiting_worker(wm);
  assert(g_nworkers == 9);
  assert(!g_manager_busy.load());
  assert(g_kevent_pending_calls.load() == 1);
  assert(g_kevent_request_calls.load() == 1);
  assert(!g_lock_held_during_kevent.load());

  // 5. Exiting non-manager worker with all-ones workloop ID does not release another thread's manager lock.
  reset_state();
  g_nworkers = 10;
  g_manager_busy.store(true);
  g_kevent_pending_value = true;
  auto* wwl = new Worker{{}};
  wwl->serving_wl = ~0ull;
  wwl->is_manager = false;
  finish_exiting_worker(wwl);
  assert(g_nworkers == 9);
  assert(g_manager_busy.load());
  assert(g_kevent_pending_calls.load() == 0);
  assert(g_kevent_request_calls.load() == 0);

  // 6. Concurrent WakeBatch::wake_one and finish_exiting_worker never free Worker before wake_one returns.
  reset_state();
  for (int i = 0; i < 400; ++i) {{
    g_nworkers = 1;
    auto* wr = new Worker{{}};
    wr->waking.fetch_add(1, std::memory_order_relaxed);
    std::atomic<bool> start{{false}};
    std::thread waker([&]() {{
      while (!start.load(std::memory_order_acquire)) sched_yield();
      WakeBatch::wake_one(wr);
    }});
    std::thread exiter([&]() {{
      while (!start.load(std::memory_order_acquire)) sched_yield();
      finish_exiting_worker(wr);
    }});
    start.store(true, std::memory_order_release);
    waker.join();
    exiter.join();
    assert(g_nworkers == 0);
  }}
  assert(g_futex_wakes.load() == 400);

  // 7. A worker that waited long enough leaves the idle list from any place in it, once.
  Worker ws[4];
  for (Worker& w : ws) w.next_idle = g_idle, g_idle = &w;  // 3 2 1 0
  assert(leave_idle(&ws[2]) && leave_idle(&ws[0]) && leave_idle(&ws[3]));
  assert(!leave_idle(&ws[2]) && g_idle == &ws[1] && !ws[1].next_idle);
  assert(leave_idle(&ws[1]) && !g_idle);

  // 8. One that leaves as it is handed a request does one of the two, never both or neither.
  for (int i = 0; i < 400; ++i) {{
    Worker w, below;
    below.next_idle = nullptr;
    w.next_idle = &below;
    g_idle = &w;
    std::atomic<bool> start{{false}};
    bool left = false;
    Worker* handed = nullptr;
    std::thread leaver([&]() {{
      while (!start.load(std::memory_order_acquire)) sched_yield();
      left = leave_idle(&w);
    }});
    start.store(true, std::memory_order_release);
    {{
      Hold h(g_wq_lock);
      handed = g_idle;
      g_idle = handed->next_idle;
    }}
    leaver.join();
    assert(left ? handed == &below && !g_idle : handed == &w && g_idle == &below);
  }}
  puts("ok workq_terminate");
  return 0;
}}
"""


class WorkqTerminateTest(unittest.TestCase):
    def setUp(self):
        self.src = THREADS_CPP.read_text(encoding="utf-8")
        self.worker_def = extract_brace_block(self.src, r"struct Worker\s*\{")
        self.wake_batch_def = extract_brace_block(self.src, r"struct WakeBatch\s*\{")
        self.finish_def = extract_brace_block(self.src, r"void finish_exiting_worker\(")
        self.leave_def = extract_brace_block(self.src, r"bool leave_idle\(")
        self.cxx = find_cxx()

    def compile_and_run(self, finish_def: str):
        code = build_harness(self.worker_def, self.wake_batch_def, finish_def, self.leave_def)
        with tempfile.TemporaryDirectory() as tmp:
            src_path = Path(tmp) / "test.cpp"
            bin_path = Path(tmp) / "test"
            src_path.write_text(code, encoding="utf-8")
            cmd = [self.cxx, "-std=c++20", "-O1", "-pthread", str(src_path), "-o", str(bin_path)]
            subprocess.run(cmd, check=True)
            return subprocess.run([str(bin_path)], capture_output=True, text=True)

    def test_finish_exiting_worker(self):
        proc = self.compile_and_run(self.finish_def)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("ok workq_terminate", proc.stdout)

    def test_every_park_ends_an_idle_worker(self):
        # park_until_request: false means the worker is off the list, so each caller must send it to its end.
        calls = re.findall(r"const bool requested = park_until_request\(", self.src)
        self.assertEqual(len(calls), 3)
        self.assertEqual(len(re.findall(r"[^\w]park_until_request\(", self.src)), 3 + 2)  # declared, defined
        self.assertEqual(len(re.findall(r"= wq_exit_regs\(", self.src)), 3)

    def test_bsdthread_terminate_delegates_to_helper(self):
        body = extract_brace_block(self.src, r"trap::Sys bsdthread_terminate\(")
        self.assertIn("finish_exiting_worker(w);", body)
        self.assertIn("w->waking.fetch_add(1", extract_brace_block(self.src, r"void start_worker\("))

    def test_negative_mutation_old_behavior_fails(self):
        old_behavior = """void finish_exiting_worker(Worker* w) {
  if (w && w->constrained) {
    {
      Hold h(g_wq_lock);
      if (w->constrained) {
        --g_constrained;
        if (!w->blocked) g_active_constrained.fetch_sub(1, std::memory_order_seq_cst);
        w->constrained = false;
        w->blocked = false;
      }
    }
    t_constrained_worker = false;
    if (g_npending_atomic.load(std::memory_order_seq_cst) > 0) wake_pending_after_block();
  }
}"""
        proc = self.compile_and_run(old_behavior)
        self.assertNotEqual(proc.returncode, 0, "Legacy behavior must fail worker teardown assertions")


if __name__ == "__main__":
    unittest.main()
