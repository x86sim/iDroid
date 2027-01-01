// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <malloc.h>
#include <unistd.h>

#include <cstddef>
#include <cstdlib>

namespace idroid::heap_seal {

// What launchd's process has on its heap when it forks for the first time (the IOKit registry, the mount table, ...) every
// process of the device inherits, and shares until one of them writes to a page. That heap is full of small holes, and a
// process's own blocks would go into them first: that gave each a copy of 1-1.8 MB of pages it only reads. So the
// holes are taken before that first fork, for good (some 0.3 MB, once), and what is allocated later goes to fresh pages.
// (Not taken and given back around each fork: giving them back writes to every one of the pages again, which leaves each
// child alone with its copy.)
inline void fill_holes() {
  static const bool on = !(getenv("IDROID_HEAP_SEAL") && atoi(getenv("IDROID_HEAP_SEAL")) == 0);  // =0: not
  if (!on) return;
  const char* end = static_cast<const char*>(sbrk(0));
  if (end == reinterpret_cast<const char*>(-1)) return;
  const char* top = end - mallinfo2().keepcost;  // the heap's free end: from here on no block is in a hole
  size_t taken = 0;
  for (size_t size = 64 << 10; size >= 24; size = size > 1024 ? size / 2 : size - 16) {
    while (taken++ < 50000) {
      void* p = malloc(size);
      if (!p) break;
      if (static_cast<const char*>(p) >= top) {  // no hole of that size is left
        free(p);
        break;
      }
    }
  }
}

}  // namespace idroid::heap_seal
