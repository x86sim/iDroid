// SPDX-License-Identifier: GPL-3.0-or-later

#include "jetsam.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace idroid::jetsam {

const char* dir() {
  static const char* d = [] {
    const char* e = getenv("IDROID_JETSAM_DIR");
    return e && *e ? e : nullptr;
  }();
  return d;
}

namespace {

void put(const char* sub, int32_t host_pid, const char* text, size_t len, bool truncate) {
  if (!dir() || host_pid <= 0) return;
  char path[1024];
  snprintf(path, sizeof path, "%s/%s/%d", dir(), sub, host_pid);
  // never O_TRUNC for a record: another process may be writing it at the same time; a record
  // is always the same length
  int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC | (truncate ? O_TRUNC : 0), 0644);
  if (fd < 0) return;
  if (len) (void)!pwrite(fd, text, len, 0);
  close(fd);
}

}  // namespace

void write(int32_t host_pid, const Record& r) {
  char line[65];
  int n = snprintf(line, sizeof line, "%d %u %llu %d %d %d", r.priority, r.dirty,
                   static_cast<unsigned long long>(r.user_data), r.bg, r.role, r.limit_mb);
  if (n < 0) return;
  if (n > 63) n = 63;
  memset(line + n, ' ', 63 - n);
  line[63] = '\n';
  put("jetsam", host_pid, line, 64, false);
}

void exe(int32_t host_pid, const char* guest_path) {
  put("exe", host_pid, guest_path, strlen(guest_path), true);
}

void pid(int32_t host_pid, int32_t guest_pid) {
  char text[16];
  int n = snprintf(text, sizeof text, "%d\n", guest_pid);
  if (n > 0) put("pid", host_pid, text, static_cast<size_t>(n), true);
}

void suspended(int32_t host_pid, bool on) {
  if (!dir() || host_pid <= 0) return;
  if (on) {
    put("suspended", host_pid, "", 0, true);  // (proc.cpp calls this at the first suspension only)
    return;
  }
  char path[1024];
  snprintf(path, sizeof path, "%s/suspended/%d", dir(), host_pid);
  unlink(path);
}

}  // namespace idroid::jetsam
