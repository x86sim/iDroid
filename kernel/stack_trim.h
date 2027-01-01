// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <pthread.h>
#include <sys/mman.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace idroid::stack_trim {

// This thread translated code since its last trim: that takes some 100-900 KB of its host stack, once, and the pages stay
// (133 MB over the 900 threads of a phone at rest).
inline thread_local bool t_deep = false;

// Gives back the pages of this thread's host stack below the part in use. Only the thread itself can: nothing else knows
// that it is not going down there right now.
inline void trim() {
  constexpr uintptr_t kPage = 4096, kMargin = 16 << 10;
  t_deep = false;
  static const bool on = !(getenv("IDROID_STACK_TRIM") && atoi(getenv("IDROID_STACK_TRIM")) == 0);  // =0: not
  if (!on) return;
  static thread_local uintptr_t low = 0, high = 0;  // (a fork's child goes on on the stack of the thread that forked)
  if (!high) {
    pthread_attr_t attr;
    void* at = nullptr;
    size_t size = 0;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) return;
    pthread_attr_getstack(&attr, &at, &size);
    pthread_attr_destroy(&attr);
    low = (reinterpret_cast<uintptr_t>(at) + kPage - 1) & ~(kPage - 1);
    high = reinterpret_cast<uintptr_t>(at) + size;
  }
  const uintptr_t sp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
  if (sp < low || sp >= high) return;  // on another stack (a signal's)
  const uintptr_t end = (sp - kMargin) & ~(kPage - 1);
  if (end > low) madvise(reinterpret_cast<void*>(low), end - low, MADV_DONTNEED);
}

}  // namespace idroid::stack_trim
