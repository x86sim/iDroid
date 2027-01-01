// SPDX-License-Identifier: GPL-3.0-or-later

// Unmaps the pages of files that an idle process only read. They stay in the page cache, from where the next access maps
// them again without I/O. It is for the page tables: the shared cache is 6 GB, a process reads a little of everywhere in it,
// and each 2 MB it touched costs it a table of 4 KB (an iPhone's processes had 565 MB of them; iOS shares those of the cache).
// Linux frees an emptied table in madvise (CONFIG_PT_RECLAIM, 6.14). A page that was written is private and is kept.
#pragma once

#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace idroid::file_trim {

// Unmaps [a, b) of a private file mapping but for the pages the file does not hold (written or swapped out). Nothing may write
// there meanwhile. False: the kernel cannot tell which those are (before 6.7).
inline bool drop_unwritten(int pagemap, uint64_t a, uint64_t b) {
#ifdef PAGEMAP_SCAN
  page_region keep[128];
  uint64_t from = a;
  const auto drop_to = [&](uint64_t to) {
    if (to > from) madvise(reinterpret_cast<void*>(from), to - from, MADV_DONTNEED);
  };
  for (uint64_t at = a; at < b;) {
    pm_scan_arg arg{};
    arg.size = sizeof arg;
    arg.start = at;
    arg.end = b;
    arg.vec = reinterpret_cast<uint64_t>(keep);
    arg.vec_len = sizeof keep / sizeof *keep;
    arg.category_inverted = arg.category_mask = PAGE_IS_FILE;
    arg.category_anyof_mask = PAGE_IS_PRESENT | PAGE_IS_SWAPPED;
    arg.return_mask = PAGE_IS_PRESENT;
    const int n = ioctl(pagemap, PAGEMAP_SCAN, &arg);
    if (n < 0 || arg.walk_end <= at) return false;
    for (int i = 0; i < n; ++i) {
      drop_to(keep[i].start);
      from = keep[i].end;
    }
    at = arg.walk_end;
  }
  drop_to(b);
  return true;
#else
  return (void)pagemap, (void)a, (void)b, false;
#endif
}

struct Mapping {
  uint64_t a, b;
  bool shared;
};

// This process's other mappings of files: shared ones, and the translations' image (*.map).
inline std::vector<Mapping> mappings(const char* maps = "/proc/self/maps") {
  std::vector<Mapping> out;
  FILE* f = fopen(maps, "re");
  if (!f) return out;
  char line[4500];
  while (fgets(line, sizeof line, f)) {
    unsigned long long a, b, inode;
    char rights[5];
    int path = 0;
    if (sscanf(line, "%llx-%llx %4s %*x %*x:%*x %llu %n", &a, &b, rights, &inode, &path) < 4 || !inode || !path) continue;
    char* name = line + path;
    name[strcspn(name, "\n")] = 0;
    const size_t n = strlen(name);
    const bool image = n > 4 && !strcmp(name + n - 4, ".map");
    if (rights[0] != 'r' || b - a < (64 << 10) || !strncmp(name, "/dev/", 5)) continue;
    if (rights[3] == 's' || image) out.push_back({a, b, rights[3] == 's'});
  }
  fclose(f);
  return out;
}

}  // namespace idroid::file_trim
