// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <sys/mman.h>

#include <cstddef>

namespace idroid {

// Room for `n` zeroed Ts while a function that needs a lot of it runs: pages of its own, which are gone when it
// returns. Not a `static thread_local` array: that one is in the static TLS block, which the C library gives every
// thread and zeroes, so each thread of each process holds all of it from its start, also where the function never runs
// (712 KB in each of a phone's ~1900 threads, 1.3 GB). mmap and not malloc, for the callers in a signal handler.
template <typename T>
class Scratch {
 public:
  explicit Scratch(size_t n) : size_(n * sizeof(T)) {
    void* p = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    p_ = p == MAP_FAILED ? nullptr : static_cast<T*>(p);
  }
  ~Scratch() {
    if (p_) munmap(p_, size_);
  }
  Scratch(const Scratch&) = delete;
  Scratch& operator=(const Scratch&) = delete;
  // null: there was no memory
  T* get() const { return p_; }

 private:
  T* p_;
  size_t size_;
};

}  // namespace idroid
