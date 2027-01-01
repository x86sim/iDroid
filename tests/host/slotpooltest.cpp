// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the storage of the process's own path caches (kernel/slot_pool.h): entries lie close together,
// dropping gives their memory back, and threads that look up, store and drop at the same time never read an
// entry that is half one thing and half another.
//   scripts/test-host.sh
#include <pthread.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

#include "../../kernel/slot_pool.h"

namespace {

struct Entry {
  std::atomic_flag busy{};
  uint32_t words[127]{};
  bool lock() { return !busy.test_and_set(std::memory_order_acquire); }
  void unlock() { busy.clear(std::memory_order_release); }
};
constexpr size_t kSlots = 512;
idroid::SlotPool<Entry, kSlots> pool;
std::atomic<bool> stop{false};
std::atomic<uint32_t> torn{0}, hits{0}, stored{0};
int failures;

void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  failures += !ok;
}

void drop() {
  pool.drop([](Entry& e) { return e.lock(); }, [](Entry& e) { e.unlock(); });
}

// Every word of an entry says which slot it is for; one that reads 0 is empty from end to end.
void* work(void* arg) {
  uint64_t rng = reinterpret_cast<uintptr_t>(arg) * 0x9e3779b97f4a7c15ull;
  while (!stop.load(std::memory_order_relaxed)) {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    const uint32_t slot = rng % kSlots;
    const bool store = rng >> 32 & 1;
    Entry* e = store ? pool.claim(slot) : pool.find(slot);
    if (!e || !e->lock()) continue;
    for (uint32_t w : e->words) torn += w != e->words[0];
    hits += !store && e->words[0] == slot + 1;
    if (store) {
      for (uint32_t& w : e->words) w = slot + 1;
      ++stored;
    }
    e->unlock();
    if ((rng >> 40) % 32 == 0) usleep(20);  // room for a drop
  }
  return nullptr;
}

}  // namespace

int main() {
  check(!pool.find(7), "an unused slot has no entry");
  Entry *a = pool.claim(7), *b = pool.claim(400);
  check(a && b == a + 1 && pool.find(7) == a && pool.claim(7) == a, "slots far apart have neighbouring entries");
  a->words[0] = 8;
  a->lock();
  drop();
  check(pool.find(7) == a && a->words[0] == 8 && pool.claim(9) == b + 1, "an entry in use stops a drop, and the pool goes on");
  a->unlock();
  drop();
  check(!pool.find(7) && !pool.find(400) && pool.drops() == 1, "a drop empties every slot");
  check(pool.claim(400) == a && a->words[0] == 0, "the memory is used again from the front, and is zero");

  pthread_t threads[6];
  for (size_t i = 0; i < 6; ++i) pthread_create(&threads[i], nullptr, work, reinterpret_cast<void*>(i + 1));
  for (int i = 0; i < 10000; ++i) {
    drop();
    usleep(100);
  }
  stop = true;
  for (pthread_t t : threads) pthread_join(t, nullptr);
  check(torn == 0, "no entry is torn by a drop");
  printf("%u looked up, %u stored, %u drops\n", hits.load(), stored.load(), pool.drops());
  check(hits && stored && pool.drops() > 20, "lookups, stores and drops all took part");
  printf("%s\n", failures ? "FAIL" : "done");
  return failures != 0;
}
