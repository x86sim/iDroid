// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of what an idle process unmaps of its files (kernel/file_trim.h): every byte reads as before, a written page
// keeps what was written, and the page tables go where the kernel frees them.
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>

#include "../../kernel/file_trim.h"

static int failures;
static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  failures += !ok;
}

static long status_kb(const char* key) {
  char line[256];
  long v = -1;
  FILE* f = fopen("/proc/self/status", "re");
  while (f && fgets(line, sizeof line, f))
    if (!strncmp(line, key, strlen(key))) v = atol(line + strlen(key));
  if (f) fclose(f);
  return v;
}

int main() {
  using namespace idroid::file_trim;
  constexpr size_t kLen = 256 << 20, kPage = 4096, kStride = 1 << 20;
  const char* tmp = getenv("TMPDIR");
  char path[512];
  snprintf(path, sizeof path, "%s/filetrimtest.XXXXXX", tmp && *tmp ? tmp : access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp");
  const int fd = mkstemp(path), pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  if (fd < 0 || pagemap < 0 || ftruncate(fd, kLen) != 0) return perror("filetrimtest"), 1;
  for (size_t at = 0; at < kLen; at += kStride) {
    const uint64_t v = at + 1;
    if (pwrite(fd, &v, sizeof v, static_cast<off_t>(at)) != sizeof v) return perror("pwrite"), 1;
  }
  auto* p = static_cast<char*>(mmap(nullptr, kLen, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0));
  auto* s = static_cast<char*>(mmap(nullptr, kLen, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
  const auto at = [](char* m, size_t o) -> volatile uint64_t& { return *reinterpret_cast<volatile uint64_t*>(m + o); };
  // private copies: the first and last page, two neighbours, one with the file's own bytes
  const size_t written[] = {0, 5 * kStride, 5 * kStride + kPage, 77 * kStride, kLen - kPage};
  const auto read_all = [&](char* m) {
    bool ok = true;
    for (size_t o = 0; o < kLen; o += kStride) ok = ok && (at(m, o) == o + 1 || at(m, o) == ~o);
    return ok;
  };
  check(read_all(p) && read_all(s), "the file reads as written");
  for (size_t o : written) at(p, o) = o == 77 * kStride ? o + 1 : ~o;
  const long tables = status_kb("VmPTE:");
  if (!drop_unwritten(pagemap, reinterpret_cast<uint64_t>(p), reinterpret_cast<uint64_t>(p) + kLen)) {
    puts("skip: this kernel has no PAGEMAP_SCAN");
    unlink(path);
    return 0;
  }
  printf("page tables %ld -> %ld KB\n", tables, status_kb("VmPTE:"));
  const auto present = [&](size_t o) {
    uint64_t e = 0;
    return pread(pagemap, &e, 8, static_cast<off_t>((reinterpret_cast<uint64_t>(p) + o) / kPage * 8)) == 8 && e >> 63;
  };
  check(!present(3 * kStride) && !present(200 * kStride) && present(written[1]), "pages that were only read are unmapped");
  bool kept = true;
  for (size_t o : written) kept = kept && at(p, o) == (o == 77 * kStride ? o + 1 : ~o);
  check(kept, "written pages keep what was written");
  check(read_all(p), "the others read as the file");
  at(s, 9 * kStride) = 42;
  bool found_private = false, found_shared = false;
  for (const Mapping& m : mappings()) {
    found_private |= m.a == reinterpret_cast<uint64_t>(p);
    found_shared |= m.shared && m.a == reinterpret_cast<uint64_t>(s);
  }
  check(!found_private && found_shared, "a private mapping is left alone, a shared one is not");
  madvise(s, kLen, MADV_DONTNEED);
  check(at(s, 9 * kStride) == 42, "a shared page keeps what was written");
  unlink(path);
  printf("%s\n", failures ? "FAIL" : "done");
  return failures != 0;
}
