// SPDX-License-Identifier: GPL-3.0-or-later

// proc_pidinfo about this process: PROC_PIDTASKALLINFO is PROC_PIDTBSDINFO's proc_bsdinfo
// followed by PROC_PIDTASKINFO's proc_taskinfo, so the sizes add up and the two halves
// agree with the flavors of their own. A buffer one byte short is refused.
// PROC_PIDUNIQIDENTIFIERINFO's proc_uniqidentifierinfo, alone and after proc_bsdinfo in
// PROC_PIDT_BSDINFOWITHUNIQID, starts with p_uuid: this program's LC_UUID (logd matches the
// sender of a message to the image its format strings are in by it).
//
// The iOS SDK has neither <libproc.h> nor <sys/proc_info.h>: the flavor numbers and the
// offsets of the fields read are those of XNU's bsd/sys/proc_info.h.
#include <errno.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <stdint.h>
#include <string.h>

#include "abi.h"

extern int proc_pidinfo(int pid, int flavor, uint64_t arg, void* buffer, int buffersize);

enum { TASKALLINFO = 2, TBSDINFO = 3, TASKINFO = 4, UNIQIDENTIFIERINFO = 17, BSDINFOWITHUNIQID = 18,
       BSDINFO_SIZE = 136, FLAG_LP64 = 0x10 };

// This program's LC_UUID (the main executable is dyld's image 0): zero without one.
static void own_uuid(uint8_t out[16]) {
  memset(out, 0, 16);
  const struct mach_header_64* h = (const struct mach_header_64*)_dyld_get_image_header(0);
  const uint8_t* c = (const uint8_t*)(h + 1);
  for (uint32_t i = 0; h && i < h->ncmds; ++i) {
    const struct load_command* lc = (const struct load_command*)c;
    if (lc->cmd == LC_UUID) {
      memcpy(out, ((const struct uuid_command*)lc)->uuid, 16);
      return;
    }
    c += lc->cmdsize;
  }
}

static uint32_t u32(const uint8_t* b, int off) {
  uint32_t v;
  memcpy(&v, b + off, 4);
  return v;
}

static uint64_t u64(const uint8_t* b, int off) {
  uint64_t v;
  memcpy(&v, b + off, 8);
  return v;
}

int main(void) {
  pid_t self = getpid();
  uint8_t bsd[512], task[512], all[512];
  memset(bsd, 0, sizeof bsd);
  memset(task, 0, sizeof task);
  memset(all, 0, sizeof all);

  errno = 0;
  int nbsd = proc_pidinfo(self, TBSDINFO, 0, bsd, sizeof bsd);
  REC("bsdinfo", "r=%d errno=%d", nbsd, nbsd > 0 ? 0 : errno);
  errno = 0;
  int ntask = proc_pidinfo(self, TASKINFO, 0, task, sizeof task);
  REC("taskinfo", "r=%d errno=%d", ntask, ntask > 0 ? 0 : errno);
  errno = 0;
  int nall = proc_pidinfo(self, TASKALLINFO, 0, all, sizeof all);
  REC("taskallinfo", "r=%d errno=%d", nall, nall > 0 ? 0 : errno);
  REC("taskallinfo is bsdinfo then taskinfo", "%d", nall == nbsd + ntask && nbsd == BSDINFO_SIZE);

  // proc_bsdinfo: pbi_flags 0, pbi_status 4, pbi_pid 12, pbi_ppid 16, pbi_uid 20, pbi_gid 24,
  // pbi_ruid 28, pbi_comm 48 (16 bytes). proc_taskinfo: pti_virtual_size 0, pti_resident_size 8.
  REC("taskallinfo names this process", "%d", u32(all, 12) == (uint32_t)self);
  REC("taskallinfo names its parent", "%d", u32(all, 16) == (uint32_t)getppid());
  REC("taskallinfo uid and gid", "%d",
      u32(all, 20) == geteuid() && u32(all, 24) == getegid() && u32(all, 28) == getuid());
  REC("taskallinfo name as bsdinfo's", "%d", strncmp((char*)all + 48, (char*)bsd + 48, 16) == 0);
  REC("taskallinfo 64-bit", "%d", (u32(all, 0) & FLAG_LP64) != 0);
  REC("taskallinfo status as bsdinfo's", "%d", u32(all, 4) == u32(bsd, 4));
  REC("taskallinfo has a virtual size", "%d", u64(all, BSDINFO_SIZE) > 0);
  REC("taskallinfo has a resident size", "%d", u64(all, BSDINFO_SIZE + 8) > 0);

  if (nall > 0) {
    errno = 0;
    int r = proc_pidinfo(self, TASKALLINFO, 0, all, nall - 1);
    REC("taskallinfo, a byte short", "r=%d errno=%d", r, r > 0 ? 0 : errno);
  }

  uint8_t own[16], uniq[256], both[512], zero[16] = {0};
  own_uuid(own);
  REC("this program has a uuid", "%d", memcmp(own, zero, 16) != 0);
  memset(uniq, 0, sizeof uniq);
  memset(both, 0, sizeof both);
  errno = 0;
  int nuniq = proc_pidinfo(self, UNIQIDENTIFIERINFO, 0, uniq, sizeof uniq);
  REC("uniqidentifierinfo", "r=%d errno=%d", nuniq, nuniq > 0 ? 0 : errno);
  REC("uniqidentifierinfo uuid is this program's", "%d", nuniq >= 16 && memcmp(uniq, own, 16) == 0);
  errno = 0;
  int nboth = proc_pidinfo(self, BSDINFOWITHUNIQID, 0, both, sizeof both);
  REC("bsdinfowithuniqid", "r=%d errno=%d", nboth, nboth > 0 ? 0 : errno);
  REC("bsdinfowithuniqid is bsdinfo then uniqidentifierinfo", "%d", nboth == BSDINFO_SIZE + nuniq);
  REC("bsdinfowithuniqid uuid is this program's", "%d",
      nboth >= BSDINFO_SIZE + 16 && memcmp(both + BSDINFO_SIZE, own, 16) == 0);

  ABI_END();
  return 0;
}
