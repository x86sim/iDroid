// SPDX-License-Identifier: GPL-3.0-or-later

// Storage for a process's own hash cache whose entries are large and mostly unused. A slot of the
// table is a number; its entry is the next one of the pool, taken at the slot's first use. So the
// used entries share pages instead of having one each, and a daemon that looks up forty paths has
// five pages of them, not forty.
//
// An entry must say by itself what it is for (the whole key), and have its own lock: after drop()
// two slots can name the same entry for a while, which then costs a miss and nothing else.
#pragma once

#include <sys/mman.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace idroid {

template <class Entry, size_t kSlots>
class SlotPool {
  static_assert(kSlots < 0xffff);
  static_assert(kSlots * sizeof(Entry) % 4096 == 0, "drop() gives whole pages back");

 public:
  // The slot's entry, or null where nothing was stored yet.
  Entry* find(size_t slot) {
    const uint16_t n = index_[slot].load(std::memory_order_acquire);
    return n && n != kTaking ? &pool_[n - 1] : nullptr;
  }

  // The slot's entry, taken from the pool if it has none. Null while another thread takes it.
  Entry* claim(size_t slot) {
    uint16_t n = 0;
    if (!index_[slot].compare_exchange_strong(n, kTaking, std::memory_order_acq_rel))
      return n == kTaking ? nullptr : &pool_[n - 1];
    const uint32_t at = used_.fetch_add(1, std::memory_order_acq_rel);
    n = kTaking;
    // Full only during a drop(): the slot stays empty, which a drop() that ended in between also made it.
    const uint16_t to = at < kSlots ? static_cast<uint16_t>(at + 1) : 0;
    return index_[slot].compare_exchange_strong(n, to, std::memory_order_acq_rel) && to ? &pool_[at] : nullptr;
  }

  // How often the memory was given back: for a reader without a lock, whose entry starts over then.
  uint32_t drops() const { return drops_.load(std::memory_order_acquire); }

  // Gives the memory back. `lock` takes an entry (false: it is in use, and nothing is dropped) and
  // `unlock` lets it go; a dropped entry reads as zeros, which must mean free and empty.
  template <class Lock, class Unlock>
  void drop(Lock&& lock, Unlock&& unlock) {
    // Meanwhile nothing new is handed out: it would lie in the last of the pages given back.
    uint32_t n = used_.exchange(kSlots, std::memory_order_acq_rel);
    if (n > kSlots) n = kSlots;
    for (uint32_t i = 0; i < n; ++i) {
      if (lock(pool_[i])) continue;
      while (i-- > 0) unlock(pool_[i]);
      used_.store(n, std::memory_order_release);
      return;  // the next time
    }
    drops_.fetch_add(1, std::memory_order_acq_rel);
    for (auto& slot : index_)
      if (slot.load(std::memory_order_relaxed)) slot.store(0, std::memory_order_release);
    if (n && madvise(pool_, (n * sizeof(Entry) + 4095) & ~size_t{4095}, MADV_DONTNEED) != 0)
      for (uint32_t i = 0; i < n; ++i) unlock(pool_[i]);
    used_.store(0, std::memory_order_release);
  }

 private:
  static constexpr uint16_t kTaking = 0xffff;
  std::atomic<uint16_t> index_[kSlots]{};
  std::atomic<uint32_t> used_{0}, drops_{0};
  alignas(4096) Entry pool_[kSlots]{};
};

}  // namespace idroid
